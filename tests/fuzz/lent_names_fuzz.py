#!/usr/bin/env python3
"""Values lent to a task under one name and written under another (#3494).

    lent_names_fuzz.py run  IRONC OUTDIR FIRST COUNT [-jN]
    lent_names_fuzz.py show SEED [--loops N]

A task may use a value of the code that started it through a checked
pointer, a list parameter, a `var` parameter, a loop variable, a `shared`
handle or a global. The owner can reach the same value under another name
while the task runs. A program here is a small tree of such names; the one
tree is written as Iron and run by the model below.

The model knows the storage: every place is a path from a root (a local, a
global, a shared object) to a cell, and a name is a path. It runs the
program once with vector clocks: a `spawn` before what its task does, what
a task did before the `await` of its handle returns, and nothing else. Two
accesses to one cell, one a write, that are not ordered and do not hold one
lock are a race. It never asks which names the checker compares.

A program the checker accepts must have no race (`MISSED` otherwise, and
the run fails). A program without a race that is refused is `coarse` when
the documented rule cannot tell (a method that may write its receiver
writes all of it, a call writes the whole of each `var` argument and of each
global its body writes, a `shared` parameter may be any object of its type, and
a pointer in a local that is assigned under a
condition or a list of pointers may be any of those stored), `name` when the
rule that compares a name with itself refuses it, `rule` when an error of
another rule does, and `strict` otherwise, which fails too.
"""
import os
import random
import subprocess
import sys

PRELUDE = '''object Board {
    var xs: [Int]
    var n: Int
    init() {
        self.xs = [0, 0, 0, 0]
        self.n = 0
    }
    func poke(k: Int) { self.xs[0] = k }
    readonly func peek() -> Int { return self.xs[0] }
}

object Outer {
    var b: Board
    var c: Board
    init() {
        self.b = Board()
        self.c = Board()
    }
}

object Ref {
    val p: *Board
}

var G: Outer = Outer()

func look(p: *Board) -> Int { return p.n }
func put(var q: Board, k: Int) { q.n = k }
func put_global(k: Int) { G.b.n = k }
'''

# form -> (type of the name, writes, text, cells below the name, the cells
# the documented rule counts)
FORMS = {
    'n': ('B', False, 'acc += {}.n', [('n',)], None),
    'x0': ('B', False, 'acc += {}.xs[0]', [('xs', 0)], None),
    'x1': ('B', False, 'acc += {}.xs[1]', [('xs', 1)], None),
    'len': ('B', False, 'acc += {}.xs.len()', [('xs', 'len')], None),
    'peek': ('B', False, 'acc += {}.peek()', [('xs', 0)], [()]),
    'look': ('B', False, 'acc += look({})', [('n',)], [()]),
    'wn': ('B', True, '{}.n = k', [('n',)], None),
    'w0': ('B', True, '{}.xs[0] = k', [('xs', 0)], None),
    'w1': ('B', True, '{}.xs[1] = k', [('xs', 1)], None),
    'poke': ('B', True, '{}.poke(k)', [('xs', 0)], [()]),
    'put': ('B', True, 'put({}, k)', [('n',)], [()]),
    'push': ('B', True, '{}.xs.push(k)', [('xs',)], [('xs',)]),
    'l0': ('L', False, 'acc += {}[0]', [(0,)], None),
    'l1': ('L', False, 'acc += {}[1]', [(1,)], None),
    'llen': ('L', False, 'acc += {}.len()', [('len',)], None),
    'wl0': ('L', True, '{}[0] = k', [(0,)], None),
    'wl1': ('L', True, '{}[1] = k', [(1,)], None),
    'lpush': ('L', True, '{}.push(k)', [()], None),
    'pg': ('-', True, 'put_global(k)', [('G', 'b', 'n')], [('G',)]),
}


class Name:
    """A name in scope: its text, its type ('O' Outer, 'B' Board, 'L' list),
    whether it may be written, and whether a task may name it."""

    def __init__(self, text, ty, writes, task):
        self.text, self.ty, self.writes, self.task = text, ty, writes, task


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed * 32452843 + 3494)
        self.count = 0
        self.funcs = []
        self.handles = []
        self.tags = set()

    def new(self, stem):
        self.count += 1
        return f'{stem}{self.count}'

    def chance(self, p):
        return self.r.random() < p

    def boards(self, names):
        """Every way to write a Board with the names."""
        out = []
        for n in names:
            if n.ty == 'O':
                out += [Name(n.text + '.b', 'B', n.writes, n.task), Name(n.text + '.c', 'B', n.writes, n.task)]
            elif n.ty == 'B':
                out.append(n)
        return out

    def lists(self, names):
        return [n for n in names if n.ty == 'L'] + \
               [Name(b.text + '.xs', 'L', b.writes, b.task) for b in self.boards(names)]

    def access(self, names, writes, in_task):
        """One access; `writes`: whether it should be a write."""
        r = self.r
        pool = [n for n in names if n.task] if in_task else names
        if writes and self.chance(0.02 if in_task else 0.08):
            return ('acc', '', 'pg', False)
        use = []
        for n in self.boards(pool):
            if not writes or n.writes:
                use += [(n.text, f) for f, v in FORMS.items() if v[0] == 'B' and v[1] == writes]
        for n in pool:
            if n.ty == 'L' and (not writes or n.writes):
                use += 2 * [(n.text, f) for f, v in FORMS.items() if v[0] == 'L' and v[1] == writes]
        if not use:
            return None
        text, form = r.choice(use)
        return ('acc', text, form, self.locks and self.chance(0.8))

    def names_of(self, names):
        """Declares some more names for what `names` reach."""
        r, out, more = self.r, [], []
        for _ in range(r.choice([0, 1, 1, 2])):
            bs = self.boards(names)
            if not bs:
                break
            how = r.choice(['ptr', 'ptr', 'ptr', 'pvar', 'ref', 'plist', 'pcond'])
            src = r.choice(bs).text
            self.tags.add(how)
            p = self.new('p')
            if how == 'ptr':
                out.append(('ptr', p, src))
                more.append(Name(p, 'B', False, True))
            elif how in ('pvar', 'pcond'):
                out.append((how, p, src, r.choice(bs).text))
                more.append(Name(p, 'B', False, True))
            elif how == 'ref':
                out.append(('ref', p, src))
                more.append(Name(p + '.p', 'B', False, True))
            else:
                out.append(('plist', p, src, r.choice(bs).text))
                more += [Name(p + '[0]', 'B', False, True), Name(p + '[1]', 'B', False, True)]
        return out, more

    def tasks(self, names, depth):
        """A task, what the code does beside it, the await, and after."""
        r = self.r
        body = []
        t = self.new('t')
        mine = [self.access(names, self.chance(0.25), True) for _ in range(r.randint(1, 2))]
        mine = [m for m in mine if m]
        if not mine:
            return body
        if self.chance(0.3):
            body.append(self.access(names, True, False))
        body.append(('spawn', t, mine))
        late = None
        if self.chance(0.2):
            late = self.new('t')
            other = self.access(names, self.chance(0.4), True)
            if other:
                body.append(('spawn', late, [other]))
            else:
                late = None
        for _ in range(r.choice([0, 1, 1, 2])):
            body.append(self.access(names, self.chance(0.7), False))
        if depth < 2 and self.funcs and self.chance(0.2):
            body.append(self.call(names))
        body.append(('await', t))
        if self.chance(0.5):
            body.append(self.access(names, True, False))
        if late:
            body.append(('await', late))
        return [s for s in body if s]

    def function(self):
        r = self.r
        kinds = [r.choice(['ptr', 'list', 'vboard', 'vlist', 'outer', 'shared']) for _ in range(r.randint(1, 3))]
        params, names = [], [Name('G', 'O', True, self.chance(0.1))] if self.chance(0.6) else []
        for k in kinds:
            p = self.new('q')
            params.append((p, k))
            self.tags.add('par_' + k)
            names.append(Name(p, {'ptr': 'B', 'list': 'L', 'vboard': 'B', 'vlist': 'L', 'outer': 'O',
                                  'shared': 'O'}[k], k not in ('ptr', 'list'),
                              k in ('ptr', 'list') or self.chance(0.3)))
            if k == 'shared':
                self.handles.append(names[-1])
        decl, more = self.names_of(names)
        body = decl + self.tasks(names + more, 1)
        if self.funcs and self.chance(0.25):
            body.append(self.call(names))
        f = self.new('work')
        self.funcs.append((f, params, [s for s in body if s]))

    def call(self, names):
        r = self.r
        f, params, _ = r.choice(self.funcs)
        args = []
        for _, k in params:
            if k in ('ptr', 'vboard'):
                pool = [b for b in self.boards(names) if k == 'ptr' or b.writes]
            elif k == 'outer':
                pool = [n for n in names if n.ty == 'O' and n.writes and n not in self.handles]
            elif k == 'shared':
                pool = [n for n in names if n in self.handles]
            else:
                pool = [n for n in self.lists(names) if k == 'list' or n.writes]
            if not pool:
                return None
            args.append(r.choice(pool).text)
        self.tags.add('call')
        return ('call', f, args)

    def program(self):
        r = self.r
        self.locks = self.chance(0.12)
        for _ in range(r.choice([0, 1, 1, 2])):
            self.function()
        names = [Name('a', 'O', True, False), Name('G', 'O', True, self.chance(0.15))]
        body = []
        if self.chance(0.4):
            names.append(Name('b', 'O', True, False))
        if self.chance(0.35):
            names.append(Name('h1', 'O', True, self.chance(0.4)))
            self.tags.add('shared')
            if self.chance(0.4):
                names.append(Name('h2', 'O', True, self.chance(0.4)))
        self.handles += [n for n in names if n.text[0] == 'h']
        decl, more = self.names_of(names)
        body += decl
        for _ in range(r.choice([1, 1, 2])):
            kind = r.choice(['task', 'task', 'call', 'call', 'each'])
            if kind == 'call' and self.funcs:
                body.append(self.call(names + more))
            elif kind == 'each':
                self.tags.add('each')
                row = self.new('row')
                here = names + more + [Name(row, 'L', False, True), Name('gs[0]', 'L', True, False)]
                body.append(('each', row, self.tasks(here, 0)))
            else:
                body += self.tasks(names + more, 0)
        body = [s for s in body if s]
        # (a function nothing calls is checked and never run)
        used, todo = set(), [body]
        code = {f: c for f, _, c in self.funcs}
        while todo:
            for s in todo.pop():
                if s[0] == 'call' and s[1] not in used:
                    used.add(s[1])
                    todo.append(code[s[1]])
                elif s[0] == 'each':
                    todo.append(s[2])
        return Prog([f for f in self.funcs if f[0] in used], body, sorted(self.tags), self.locks)


class Prog:
    def __init__(self, funcs, body, tags, locks):
        self.funcs, self.body, self.tags, self.locks = funcs, body, tags, locks


# ---------------------------------------------------------------- as Iron

PARAM = {'ptr': '{}: *Board', 'list': '{}: [Int]', 'vboard': 'var {}: Board', 'vlist': 'var {}: [Int]',
         'outer': 'var {}: Outer', 'shared': '{}: shared Outer'}


def render(prog, loops=0):
    out = [PRELUDE]
    lock = ['m: shared Mutex[Int]'] if prog.locks else []

    def access(s, pad):
        _, name, form, locked = s
        text = FORMS[form][2].format(name)
        head = f'{pad}for k in range({loops or 1}) '
        if locked:
            return [head + '{', pad + '    val g = m.lock()', pad + '    ' + text,
                    pad + '    acc += g.get()', pad + '}']
        return [head + '{ ' + text + ' }']

    def block(body, pad):
        lines = []
        for s in body:
            if s[0] == 'acc':
                lines += access(s, pad)
            elif s[0] == 'ptr':
                lines.append(f'{pad}val {s[1]}: *Board = {s[2]}')
            elif s[0] == 'pvar':
                lines += [f'{pad}var {s[1]}: *Board = {s[2]}', f'{pad}acc += {s[1]}.n', f'{pad}{s[1]} = {s[3]}']
            elif s[0] == 'pcond':
                lines += [f'{pad}var {s[1]}: *Board = {s[2]}', f'{pad}if acc == 0 ' + '{ ' + f'{s[1]} = {s[3]}' + ' }']
            elif s[0] == 'ref':
                lines.append(f'{pad}val {s[1]} = Ref({s[2]})')
            elif s[0] == 'plist':
                lines.append(f'{pad}val {s[1]}: [*Board] = [{s[2]}, {s[3]}]')
            elif s[0] == 'spawn':
                lines += [f'{pad}val {s[1]} = spawn("{s[1]}") ' + '{', pad + '    var acc = 0']
                lines += block(s[2], pad + '    ')
                lines += [pad + '    println("{acc >= 0}")', pad + '}']
            elif s[0] == 'await':
                lines.append(f'{pad}await {s[1]}')
            elif s[0] == 'call':
                lines.append(f'{pad}{s[1]}({", ".join(s[2] + (["m"] if prog.locks else []))})')
            elif s[0] == 'each':
                lines += [f'{pad}for {s[1]} in gs ' + '{'] + block(s[2], pad + '    ') + [pad + '}']
        return lines

    for f, params, body in prog.funcs:
        ps = [PARAM[k].format(p) for p, k in params] + lock
        out += [f'func {f}({", ".join(ps)}) ' + '{', '    var acc = 0'] + block(body, '    ')
        out += ['    println("{acc >= 0}")', '}', '']
    out += ['//iron:borrow', 'func main() {', '    var acc = 0', '    var a = Outer()', '    var b = Outer()',
            '    val h1 = shared Outer()', '    val h2 = shared Outer()',
            '    var gs: [[Int]] = [[1, 2], [3, 4]]']
    if prog.locks:
        out.append('    val m = shared Mutex[Int](0)')
    out += block(prog.body, '    ')
    out += ['    gs[1][1] = acc', '    a.b.n = acc', '    b.b.n = acc', '    h2.b.n = h1.b.n',
            '    println("{acc >= 0}")', '}']
    return '\n'.join(out) + '\n'


# ------------------------------------------------------------ the one run

class Run:
    """The accesses of the run: (path, write, thread, clock, locked, text)."""

    def __init__(self, prog, coarse=False):
        self.prog, self.coarse = prog, coarse
        self.events = []
        self.threads = 1
        self.funcs = {f: (params, body) for f, params, body in prog.funcs}
        env = {'a': [('a',)], 'b': [('b',)], 'G': [('G',)], 'h1': [('h1',)], 'h2': [('h2',)]}
        for i in range(2):
            env[f'gs[{i}]'] = [('gs', i)]
        self.block(prog.body, env, 0, {0: 1}, {})

    def writes_global(self, body):
        for s in body:
            if s[0] == 'acc' and FORMS[s[2]][1] and (s[2] == 'pg' or s[1].startswith('G')):
                return True
            if s[0] == 'spawn' and self.writes_global(s[2]):
                return True
            if s[0] == 'call' and (self.writes_global(self.funcs[s[1]][1]) or any(
                    k[0] == 'v' and a.startswith('G') for (_, k), a in zip(self.funcs[s[1]][0], s[2]))):
                return True
        return False

    def paths(self, text, env):
        """The places a name may be: one, but for the coarse reading."""
        for k in sorted(env, key=len, reverse=True):
            if text == k or (text.startswith(k) and text[len(k)] == '.'):
                rest = tuple(x for x in text[len(k):].split('.') if x)
                return [p + rest for p in env[k]]
        raise KeyError(text)

    def access(self, s, env, tid, clock):
        _, name, form, locked = s
        _, write, _, cells, wide = FORMS[form]
        for c in (wide if self.coarse and wide else cells):
            for at in [()] if form == 'pg' else self.paths(name, env):
                self.events.append((at + c, write, tid, dict(clock), locked, f'{name}:{form}'))

    def block(self, body, env, tid, clock, done):
        env = dict(env)
        for s in body:
            if s[0] == 'acc':
                self.access(s, env, tid, clock)
            elif s[0] == 'ptr':
                env[s[1]] = self.paths(s[2], env)
            elif s[0] in ('pvar', 'pcond'):
                first, last = self.paths(s[2], env), self.paths(s[3], env)
                if s[0] == 'pvar':
                    self.events += [(p + ('n',), False, tid, dict(clock), False, s[1]) for p in first]
                # (`acc` is 0 or more; which way is taken is not known here)
                env[s[1]] = last if s[0] == 'pvar' else first + last
            elif s[0] == 'ref':
                env[s[1] + '.p'] = self.paths(s[2], env)
            elif s[0] == 'plist':
                one, two = self.paths(s[2], env), self.paths(s[3], env)
                env[s[1] + '[0]'] = one + two if self.coarse else one
                env[s[1] + '[1]'] = one + two if self.coarse else two
            elif s[0] == 'spawn':
                t = self.threads
                self.threads += 1
                child = dict(clock)
                child[t] = 1
                self.block(s[2], env, t, child, {})
                done[s[1]] = (t, child)
                clock[tid] += 1
            elif s[0] == 'await':
                t, child = done[s[1]]
                for k, v in child.items():
                    clock[k] = max(clock.get(k, 0), v)
            elif s[0] == 'call':
                params, code = self.funcs[s[1]]
                for (p, k), arg in zip(params, s[2]):
                    if self.coarse and k in ('vboard', 'vlist', 'outer', 'shared'):
                        self.events += [(at, True, tid, dict(clock), False, f'{arg}:{s[1]}')
                                        for at in self.paths(arg, env)]
                inner = {'G': [('G',)]}
                if self.coarse and self.writes_global(code):
                    self.events.append((('G',), True, tid, dict(clock), False, s[1]))
                for (p, k), arg in zip(params, s[2]):
                    # (a `shared` parameter may be any object of its type)
                    inner[p] = [('h1',), ('h2',)] if self.coarse and k == 'shared' else self.paths(arg, env)
                self.block(code, inner, tid, clock, {})
            elif s[0] == 'each':
                for i in range(2):
                    turn = dict(env)
                    turn[s[1]] = [('gs', j) for j in range(2)] if self.coarse else [('gs', i)]
                    self.block(s[2], turn, tid, clock, {})

    def races(self):
        out = []
        for i, (p, w, t, c, lk, x) in enumerate(self.events):
            for q, w2, t2, c2, lk2, y in self.events[i + 1:]:
                if t == t2 or not (w or w2) or (lk and lk2):
                    continue
                n = min(len(p), len(q))
                if p[:n] != q[:n]:
                    continue
                if c2.get(t, 0) >= c[t] or c.get(t2, 0) >= c2[t2]:
                    continue
                out.append((x, y))
        return out


# --------------------------------------------------------------- the runs

def check(ironc, path):
    # The rule of a marked program, with no cache between the runs.
    p = subprocess.run([ironc, 'check', '--borrow-check', '--no-borrow-cache', path], capture_output=True,
                       text=True, timeout=300)
    errs = [ln for ln in (p.stdout + p.stderr).split('\n') if ln.startswith('error')]
    if any('E0379' in e or 'E0380' in e for e in errs):
        return 'reject', next(e for e in errs if 'E0379' in e or 'E0380' in e)
    if errs or p.returncode:
        return 'other', (errs or ['exit ' + str(p.returncode)])[0]
    return 'accept', ''


def one(job):
    ironc, outdir, seed = job
    prog = Gen(seed).program()
    path = os.path.join(outdir, f'lent{seed}.iron')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(render(prog))
    racy = Run(prog).races()
    got, why = check(ironc, path)
    if got == 'other':
        status = 'rule' if any(c in why for c in ('E0377', 'E0328', 'E0370', 'E0376')) else 'other'
    elif got == 'accept':
        status = 'MISSED' if racy else 'ok'
    elif racy:
        status = 'race'
    elif 'one value in this call' not in why and 'it as `' not in why:
        status = 'name'
    else:
        status = 'coarse' if Run(prog, coarse=True).races() else 'strict'
    if status not in ('MISSED', 'strict', 'other'):
        os.remove(path)
    return seed, status, why, racy[:2], prog.tags


def run(ironc, outdir, seeds, jobs):
    from concurrent.futures import ProcessPoolExecutor
    os.makedirs(outdir, exist_ok=True)
    work = [(ironc, outdir, s) for s in seeds]
    with ProcessPoolExecutor(jobs) as pool:
        results = list(pool.map(one, work, chunksize=8))
    tot, bad = {}, 0
    with open(os.path.join(outdir, 'verdicts.txt'), 'w', encoding='utf-8') as log:
        for seed, status, why, racy, tags in results:
            tot[status] = tot.get(status, 0) + 1
            log.write(f'{seed} {status} {",".join(tags)} {racy} {why}\n')
            if status in ('MISSED', 'strict', 'other'):
                bad += 1
                if bad <= 40:
                    print(f'{status} seed {seed} {tags} {racy} {why}')
    print('lent names: ' + ', '.join(f'{k} {v}' for k, v in sorted(tot.items())))
    if bad or not tot.get('ok') or not tot.get('race'):
        return 1
    print('lent_names_fuzz OK')
    return 0


def main(argv):
    if len(argv) >= 3 and argv[1] == 'show':
        loops = int(argv[argv.index('--loops') + 1]) if '--loops' in argv else 0
        prog = Gen(int(argv[2])).program()
        print(render(prog, loops))
        print('-- races:', Run(prog).races(), file=sys.stderr)
        return 0
    if len(argv) >= 6 and argv[1] == 'run':
        jobs = next((int(a[2:]) for a in argv if a.startswith('-j')), 1)
        first = int(argv[4])
        return run(os.path.abspath(argv[2]), argv[3], range(first, first + int(argv[5])), jobs)
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
