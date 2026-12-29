#!/usr/bin/env python3
"""Views taken before a `spawn` and used beside the task (#2440).

    lent_views_fuzz.py run  IRONC OUTDIR FIRST COUNT [-jN]
    lent_views_fuzz.py show SEED [--loops N]

A task may not capture a view, so the task names the list, and the code
beside it has views of that list: taken of it, cut out of another view,
handed back by a function or a method, assigned, or left in a `var` view
parameter. What a view shows is written in many ways: an element, `fill()`,
`copy_from()`, a function the view is given to.

The model knows the elements. A view is a list, a start and a length, and a
use of a view is a use of elements of that list. The program runs once: what
stands between the `spawn` and the `await` is beside the task. An element
both use, one of them to write it, is a race. The model never asks what the
checker takes for one place.

A program the checker accepts must have no race (`MISSED` otherwise, and the
run fails). One without a race that is refused is `coarse` when the
documented rule cannot tell (a view is anywhere in what it was taken of, one
that is assigned under a condition is of either, and `view_mut()` beside the
task writes all of the binding it is called on), `rule` when an error of another rule
refuses it, and `strict` otherwise, which fails too.
"""
import os
import random
import subprocess
import sys

PRELUDE = '''object Pair {
    var xs: [Int]
    var ys: [Int]
    init() {
        self.xs = [1, 2, 3, 4]
        self.ys = [1, 2, 3, 4]
    }
}
object Cut {
    val n: Int
    init() { self.n = 2 }
    func tail(w: ViewMut[Int]) -> ViewMut[Int] { return w.slice(1, w.len()) }
}
interface Sink { func eat(w: ViewMut[Int], k: Int) }
object One impl Sink { func eat(w: ViewMut[Int], k: Int) { w[0] = k } }
object Two impl Sink { func eat(w: ViewMut[Int], k: Int) { w[0] = k + 1 } }

func put(w: ViewMut[Int], k: Int) { w[0] = k }
func mid(w: ViewMut[Int], k: Int) { put(w, k) }
func tell(w: ViewMut[Int]) -> Int { return w[0] }
func look(w: View[Int]) -> Int { return w[0] }
func head(w: ViewMut[Int]) -> ViewMut[Int] { return w.slice(0, 1) }
func aim(var d: ViewMut[Int], s: ViewMut[Int]) { d = s }
func run(f: func(ViewMut[Int], Int) -> Void, w: ViewMut[Int], k: Int) { f(w, k) }
func work(w: ViewMut[Int], q: [Int]) {
    var acc = 0
    val t = spawn("w") {
        var sum = 0
        for k in range(LOOPS) { sum += q[0] }
        println("{sum >= 0}")
    }
    for k in range(LOOPS) { put(w, k) }
    await t
}
'''

LISTS = ('a', 'b', 'o.xs', 'o.ys', 'rows[0]', 'rows[1]')

# form -> (text, elements read, elements written, the rule takes it for a
# write); an element by its place in the view, 'all' for each of them
USES = {
    'read': ('acc += {}[0]', [0], [], False),
    'len': ('acc += {}.len()', [], [], False),
    'list': ('acc += {}.to_list()[0]', 'all', [], False),
    'look': ('acc += look({})', [0], [], False),
    'as_view': ('acc += look({}.as_view())', [0], [], False),
    'tell': ('acc += tell({})', [0], [], False),
    'item': ('{}[0] = k', [], [0], True),
    'add': ('{}[0] += k', [0], [0], True),
    'fill': ('{}.fill(k)', [], 'all', True),
    'put': ('put({}, k)', [], [0], True),
    'mid': ('mid({}, k)', [], [0], True),
    'value': ('fput({}, k)', [], [0], True),
    'run': ('run(put, {}, k)', [], [0], True),
    'eat': ('sink.eat({}, k)', [], [0], True),
}


def root(lst):
    return lst.split('.')[0].split('[')[0]


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed * 86028121 + 2440)
        self.count = 0
        self.views = {}       # name -> (the views it may be, the one it is)
        self.body = []        # lines, and ('use', ...) before they are written
        self.now = 'before'
        self.beside, self.task, self.wide, self.wide_task = [], [], [], []
        self.races = []
        self.roots = set()    # `view_mut()` was called on a part of these beside the task
        self.build()

    def new(self, stem):
        self.count += 1
        return f'{stem}{self.count}'

    def source(self):
        """A view to take: (text, what it may be, what it is)."""
        r = self.r
        if self.views and r.random() < 0.55:
            name = r.choice(sorted(self.views))
            may, at = self.views[name]
            how = r.choice(['same', 'slice', 'slice', 'head', 'tail', 'value'])
        else:
            lst = r.choice(self.near) if r.random() < 0.6 else r.choice(LISTS)
            name, may, at = f'{lst}.view_mut()', {lst}, (lst, 0, 4)
            how = r.choice(['same', 'same', 'same', 'slice', 'head', 'tail'])
            if self.now == 'beside':
                self.roots.add(root(lst))
        lst, start, size = at
        if how == 'slice':
            i = r.randrange(size)
            j = r.randint(i + 1, size)
            return f'{name}.slice({i}, {j})', may, (lst, start + i, j - i)
        if how in ('head', 'value'):
            return f'{"head" if how == "head" else "fhead"}({name})', may, (lst, start, 1)
        if how == 'tail' and size > 1:
            return f'cut.tail({name})', may, (lst, start + 1, size - 1)
        return name, may, at

    def declare(self):
        r = self.r
        text, may, at = self.source()
        v = self.new('v')
        how = r.choice(['val', 'val', 'val', 'var', 'if', 'match', 'aim'])
        if how in ('val', 'var'):
            self.body.append(f'    val {v} = {text}' if how == 'val' else f'    var {v}: ViewMut[Int] = {text}')
        else:
            other, may2, at2 = self.source()
            if how == 'match':
                one = r.random() < 0.5
                self.body += [f'    val {v} = match one ' + '{', f'        {1 if one else 2} -> {text}',
                              f'        else -> {other}', '    }']
                may, at = may | may2, at if one else at2
            elif how == 'if':
                one = r.random() < 0.5
                self.body += [f'    var {v} = {text}', f'    if one == {1 if one else 2} ' + '{ ' + f'{v} = {other}' + ' }']
                may, at = may | may2, at2 if one else at
            else:
                self.body += [f'    var {v} = {text}', f'    aim({v}, {other})']
                may, at = may | may2, at2
        self.views[v] = (may, at)

    def note(self, may, at, read, written, wide):
        lst, start, size = at
        for cells, write in ((read, False), (written, True)):
            for i in range(size) if cells == 'all' else cells:
                self.beside.append((lst, start + i, write))
        self.wide += [(m, wide) for m in may]

    def use(self):
        r = self.r
        if r.random() < 0.12:
            to, may, at = self.source()
            of, may2, at2 = self.source()
            if at2[2] <= at[2]:
                self.body.append(f'    for k in range(LOOPS) {{ {to}.copy_from({of}) }}')
                if self.now == 'beside':
                    self.note(may, (at[0], at[1], at2[2]), [], 'all', True)
                    self.note(may2, at2, 'all', [], False)
            return
        name = r.choice(sorted(self.views))
        if r.random() < 0.08:
            lst = r.choice(LISTS)
            may, at = self.views[name]
            self.body.append(f'    work({name}, {lst})')
            # `work` is a task of its own beside the write of its view.
            if (lst, 0) == at[:2]:
                self.races.append(('work', name, lst))
            self.pairs |= lst in may
            if self.now == 'beside':
                self.note(may, at, [], [0], True)
                self.beside.append((lst, 0, False))
                self.wide.append((lst, False))
            return
        text, (may, at) = name, self.views[name]
        if r.random() < 0.3:
            text, may, at = self.source()
        form = r.choice(sorted(USES))
        line, read, written, wide = USES[form]
        self.body.append(f'    for k in range(LOOPS) {{ {line.format(text)} }}')
        if self.now == 'beside':
            self.note(may, at, read, written, wide)

    def build(self):
        r = self.r
        self.pairs = False
        self.near = r.sample(LISTS, 2)
        for _ in range(r.randint(1, 4)):
            self.declare()
        if r.random() < 0.3:
            self.use()
        # What the task reads, by the list's own name.
        for _ in range(r.randint(1, 2)):
            lst, i = r.choice(self.near) if r.random() < 0.75 else r.choice(LISTS), r.randrange(4)
            self.task.append((lst, i))
        self.body += ['    val t = spawn("t") {', '        var sum = 0'] + \
                     [f'        for k in range(LOOPS) {{ sum += {lst}[{i}] }}' for lst, i in self.task] + \
                     ['        println("{sum >= 0}")', '    }']
        self.now = 'beside'
        for _ in range(r.randint(1, 3)):
            self.use()
        self.now = 'after'
        self.body.append('    await t')
        if r.random() < 0.4:
            self.use()
        for lst, i in self.task:
            self.races += [(lst, i)] if (lst, i, True) in self.beside else []

    def coarse(self):
        return self.pairs or any(root(lst) in self.roots for lst, _ in self.task) or any((lst, True) in self.wide for lst, _ in self.task)


def render(prog, loops=0):
    out = [PRELUDE, '//iron:borrow', 'func main() {', '    var acc = 0', '    var a = [1, 2, 3, 4]',
           '    var b = [1, 2, 3, 4]', '    var o = Pair()', '    var rows = [[1, 2, 3, 4], [1, 2, 3, 4]]',
           '    var cut = Cut()', '    var one = 1', '    if a.len() == 9 { one = 2 }', '    val fput = put',
           '    val fhead = head', '    var sink: Sink = One()', '    if one == 2 { sink = Two() }'] + prog.body + \
          ['    println("{acc >= 0}")', '    println("{a[0] + b[0] + o.xs[0] + o.ys[0] + rows[0][0] >= 0}")', '}']
    return '\n'.join(out).replace('LOOPS', str(loops or 1)) + '\n'


def one(job):
    ironc, outdir, seed = job
    prog = Gen(seed)
    path = os.path.join(outdir, f'views{seed}.iron')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(render(prog))
    p = subprocess.run([ironc, 'check', '--borrow-check', '--no-borrow-cache', path], capture_output=True,
                       text=True, timeout=300)
    errs = [ln for ln in (p.stdout + p.stderr).split('\n') if ln.startswith('error')]
    race = [e for e in errs if 'E0379' in e]
    if race:
        status = 'race' if prog.races else 'coarse' if prog.coarse() else 'strict'
    elif errs or p.returncode:
        status = 'rule' if errs and 'E0370' in errs[0] else 'other'
    else:
        status = 'MISSED' if prog.races else 'ok'
    if status not in ('MISSED', 'strict', 'other'):
        os.remove(path)
    return seed, status, (errs or [''])[0], prog.races[:2]


def run(ironc, outdir, seeds, jobs):
    from concurrent.futures import ProcessPoolExecutor
    os.makedirs(outdir, exist_ok=True)
    with ProcessPoolExecutor(jobs) as pool:
        results = list(pool.map(one, [(ironc, outdir, s) for s in seeds], chunksize=8))
    tot, bad = {}, 0
    with open(os.path.join(outdir, 'verdicts.txt'), 'w', encoding='utf-8') as log:
        for seed, status, why, races in results:
            tot[status] = tot.get(status, 0) + 1
            log.write(f'{seed} {status} {races} {why}\n')
            if status in ('MISSED', 'strict', 'other'):
                bad += 1
                if bad <= 40:
                    print(f'{status} seed {seed} {races} {why}')
    print('lent views: ' + ', '.join(f'{k} {v}' for k, v in sorted(tot.items())))
    if bad or not tot.get('ok') or not tot.get('race'):
        return 1
    print('lent_views_fuzz OK')
    return 0


def main(argv):
    if len(argv) >= 3 and argv[1] == 'show':
        loops = int(argv[argv.index('--loops') + 1]) if '--loops' in argv else 0
        prog = Gen(int(argv[2]))
        print(render(prog, loops))
        print('-- races:', prog.races, file=sys.stderr)
        return 0
    if len(argv) >= 6 and argv[1] == 'run':
        jobs = next((int(a[2:]) for a in argv if a.startswith('-j')), 1)
        first = int(argv[4])
        return run(os.path.abspath(argv[2]), argv[3], range(first, first + int(argv[5])), jobs)
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
