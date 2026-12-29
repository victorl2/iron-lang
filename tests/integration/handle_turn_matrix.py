#!/usr/bin/env python3
"""An object of an earlier loop turn, by the way it is kept (#2556).

Each turn makes a new object, a task uses it, and something declared outside
the turn keeps it. The next turn changes the object through what kept it
while the task of the turn before may still read it. Every such program must
be E0379 with `--borrow-check=on` and `strict`. The same program that awaits
the task inside the turn has nothing to race on and must pass.

The cells are the ways to keep the object by the kinds of loop, by the ways
the task is started and by the order of the statements; then loops and
functions of other shapes, and handles to other types.

A task whose handle is a `val` of the turn is waited for at the end of the
turn, so it does not race; the checker counts only an `await` (manual 6.9.9).
Such programs are not in this matrix.

    handle_turn_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

# Declarations. A program gets those it names, and those they name: a helper
# that races on its own would make every program fail.
# (No helper is given the object and starts the task: such a call is refused
# whatever follows it, #1840.)
DECLS = '''object Cell { var v: Int
    init(v: Int) { self.v = v } }
object Holder { var c: shared Cell
    init(c: shared Cell) { self.c = c }
    func put(c: shared Cell) { self.c = c }
    func hit() { self.c.v += 1 } }
object MaybeHolder { var c: shared Cell?
    init() { self.c = null } }
object Boxed[T] { var x: T
    init(x: T) { self.x = x } }
object Node { var v: Int
    var next: shared Node?
    init(next: shared Node?) { self.v = 0 self.next = next } }
enum Slot { Has(shared Cell), Empty }
var G: shared Cell = shared Cell(0)
func gput(c: shared Cell) { G = c }
func ghit() { G.v += 1 }
func look(c: shared Cell) -> Int { var s = 0 for k in range(20000) { s = s + c.v } return s }
func hit(c: shared Cell) { for k in range(20000) { c.v += 1 } }
func hit_node(n: shared Node) { n.v += 1 }
func through(h: Holder) { val c = h.c hit(c) }
func same(c: shared Cell) -> shared Cell { return c }
func fresh() -> shared Cell { return shared Cell(0) }
func idt[T](x: T) -> T { return x }
func pick(a: shared Cell, b: shared Cell) -> shared Cell { if a.v > 3 { return a } return b }
func set(var d: shared Cell, c: shared Cell) { d = c }
func putp(var h: Holder, c: shared Cell) { h.c = c }
func launch() -> shared Cell {
    val c = shared Cell(0)
    spawn("t") { println("task {look(c)}") return 0 }
    return c
}
func turn(var last: shared Cell) {
    val c = shared Cell(0)
    hit(last)
    spawn("t") { println("task {look(c)}") return 0 }
    last = c
}
func rec(n: Int, last: shared Cell) {
    if n == 0 { return }
    hit(last)
    val c = shared Cell(0)
    spawn("t") { println("task {look(c)}") return 0 }
    rec(n - 1, c)
}
object Svc {
    var last: shared Cell
    init() { self.last = shared Cell(0) }
    func step() {
        val c = shared Cell(0)
        self.last.v += 1
        spawn("t") { println("task {look(c)}") return 0 }
        self.last = c
    }
}
func launch_wait() -> shared Cell {
    val c = shared Cell(0)
    val t = spawn("t") { println("task {look(c)}") return 0 }
    println("{await t}")
    return c
}
func turn_wait(var last: shared Cell) {
    val c = shared Cell(0)
    hit(last)
    val t = spawn("t") { println("task {look(c)}") return 0 }
    println("{await t}")
    last = c
}
func rec_wait(n: Int, last: shared Cell) {
    if n == 0 { return }
    hit(last)
    val c = shared Cell(0)
    val t = spawn("t") { println("task {look(c)}") return 0 }
    println("{await t}")
    rec_wait(n - 1, c)
}
object SvcWait {
    var last: shared Cell
    init() { self.last = shared Cell(0) }
    func step() {
        val c = shared Cell(0)
        self.last.v += 1
        val t = spawn("t") { println("task {look(c)}") return 0 }
        println("{await t}")
        self.last = c
    }
}
'''
CHUNKS = [c for c in re.split(r'(?m)^(?=func |object |enum |var )', DECLS) if c]

N = 'shared Cell(0)'
# name: (declared before the loop, how the turn keeps `cell`, the use of what was kept)
KEEPS = {
    'var':             (f'var last = {N}', 'last = cell', 'hit(last)'),
    'var_call':        (f'var last = {N}', 'last = same(cell)', 'hit(last)'),
    'var_some_turns':  (f'var last = {N}', 'if i == 0 { last = cell }', 'hit(last)'),
    'var_argument':    (f'var last = {N}', 'set(last, cell)', 'hit(last)'),
    'var_copied':      (f'var last = {N}', 'last = cell', 'val p = last\nhit(p)'),
    'two_back':        (f'var last = {N}\nvar older = {N}', 'older = last\nlast = cell', 'hit(older)'),
    'optional':        ('var last: shared Cell? = null', 'last = cell', 'val q = last\nif q != null { hit(q) }'),
    'field':           (f'var h = Holder({N})', 'h.c = cell', 'hit(h.c)'),
    'field_shared':    (f'val h = shared Holder({N})', 'h.c = cell', 'hit(h.c)'),
    'field_optional':  ('var h = MaybeHolder()', 'h.c = cell', 'val q = h.c\nif q != null { hit(q) }'),
    'method':          (f'var h = Holder({N})', 'h.put(cell)', 'h.hit()'),
    'method_shared':   (f'val h = shared Holder({N})', 'h.put(cell)', 'h.hit()'),
    'holder_replaced': (f'var h = Holder({N})', 'h = Holder(cell)', 'h.hit()'),
    'holder_given':    (f'var h = Holder({N})', 'h = Holder(cell)', 'through(h)'),
    'holder_argument': (f'var h = Holder({N})', 'putp(h, cell)', 'h.hit()'),
    'list_push':       (f'var l: [shared Cell] = [{N}]', 'l.push(cell)', 'hit(l[l.len() - 1])'),
    'list_element':    (f'var l: [shared Cell] = [{N}]', 'l[0] = cell', 'hit(l[0])'),
    'list_loop':       ('var l: [shared Cell] = []', 'l.push(cell)', 'for x in l { hit(x) }'),
    'list_replaced':   ('var l: [shared Cell] = []', 'l = [cell]', 'for x in l { hit(x) }'),
    'map':             ('var m = Map[Int, shared Cell]()', 'm.put(1, cell)', 'val q = m.get(1)\nif q != null { hit(q) }'),
    'tuple':           (f'var p = ({N}, 1)', 'p = (cell, i)', 'val (a, b) = p\nhit(a)'),
    'enum':            ('var s = Slot.Empty', 's = Slot.Has(cell)',
                        'match s {\n    Slot.Has(x) -> { hit(x) }\n    Slot.Empty -> {}\n}'),
    'channel':         (f'val ch = Channel[shared Cell](4)\nch.send({N})', 'ch.send(cell)', 'val q = ch.recv()\nhit(q)'),
    'global':          ('', 'G = cell', 'hit(G)'),
    'global_function': ('', 'gput(cell)', 'ghit()'),
    'weak':            ('var w = G.weak()', 'w = cell.weak()\nG = cell', 'val q = w.shared()\nif q != null { hit(q) }'),
    'mutex':           (f'val m = Mutex({N})', 'm.lock().set(cell)', 'm.lock().get().v += 1'),
    'lambda_keeps':    (f'var last = {N}\nval put = func(c: shared Cell) {{ last = c }}', 'put(cell)', 'hit(last)'),
    'lambda_uses':     (f'var last = {N}\nval use = func() {{ last.v += 1 }}', 'last = cell', 'use()'),
    'lambda_var':      ('var f = func() { println("x") }', 'f = func() { cell.v += 1 }', 'f()'),
    'lambda_list':     ('var fs: [func() -> Void] = []', 'fs.push(func() { cell.v += 1 })', 'for f in fs { f() }'),
}
LOOPS = {
    'range':  'for i in range(3) {\n%s\n}',
    'while':  'var i = 0\nwhile i < 3 {\n%s\n    i += 1\n}',
    'list':   'for i in [0, 1, 2] {\n%s\n}',
    'nested': 'for j in range(2) {\n    for i in range(2) {\n%s\n    }\n}',
    'block':  'for i in range(3) {\n    if i >= 0 {\n%s\n    }\n}',
}
TASK = 'spawn("t") { println("task {look(cell)}") return 0 }'
AWAITED = 'val t = ' + TASK + '\nprintln("{await t}")'
STARTS = {
    'spawn':  TASK,
    'lambda': 'val go = func() { ' + TASK + ' }\ngo()',
    'alias':  'val e = cell\n' + TASK.replace('cell', 'e'),
}
NEW = 'val cell = shared Cell(0)\n'
LAST = 'var last = shared Cell(0)\n'


def indent(text, by=8):
    return '\n'.join(' ' * by + l if l else l for l in text.split('\n'))


def program(body):
    used, text, grew = set(), body, True
    while grew:
        grew = False
        for c in CHUNKS:
            name = re.match(r'\w+ (\w+)', c).group(1)
            if c not in used and re.search(rf'\b{name}\b', text):
                used.add(c)
                text += c
                grew = True
    return ''.join(c for c in CHUNKS if c in used) + 'func main() {\n' + indent(body, 4) + '\n}\n'


def loop(body, head='for i in range(3)'):
    return head + ' {\n' + indent(body, 4) + '\n}'


def keeps():
    bad, good = {}, {}
    for kn, (decl, keep, use) in KEEPS.items():
        def cell(*parts, new=NEW, shape='range', after=''):
            return program(decl + '\n' + LOOPS[shape] % indent(new + '\n'.join(parts)) + after)
        for ln in LOOPS:
            for sn, start in STARTS.items():
                if ln != 'range' and sn != 'spawn':
                    continue
                bad[f'{kn}.{ln}.{sn}.kept_after'] = cell(use, start, keep, shape=ln)
                bad[f'{kn}.{ln}.{sn}.kept_before'] = cell(use, keep, start, shape=ln)
        bad[f'{kn}.var_cell'] = cell(use, TASK, keep, new=NEW.replace('val', 'var'))
        bad[f'{kn}.made_by_call'] = cell(use, TASK, keep, new='val cell = fresh()\n')
        bad[f'{kn}.task_writes'] = cell(use, 'spawn("t") { hit(cell) return 0 }', keep)
        bad[f'{kn}.after_the_loop'] = cell(TASK, keep, after='\n' + use)
        good[f'{kn}.awaited'] = cell(use, AWAITED, keep)
        # What is kept is another object. (`global_function`: the global has
        # no object of its own to the checker, so its use is refused.)
        if kn != 'global_function':
            good[f'{kn}.other'] = cell(use, TASK, re.sub(r'\bcell\b', 'mine', keep), new=NEW + NEW.replace('cell', 'mine'))
    return bad, good


def shapes():
    """(name, text, the same without a race or None)"""
    wait = lambda s: s.replace(TASK, AWAITED)
    body = NEW + 'hit(last)\n' + TASK + '\nlast = cell'
    lam = LAST + 'val f = func() {\n' + indent(body, 4) + '\n}\n'
    out = {
        'alias_kept':     LAST + loop(NEW + 'hit(last)\nval e = cell\n' + TASK + '\nlast = e'),
        'alias_var':      LAST + loop(NEW + 'hit(last)\nvar e = shared Cell(0)\ne = cell\n' + TASK + '\nlast = e'),
        'outer_var':      loop(LAST + loop(body, 'for j in range(3)')),
        'inner_loops':    LAST + loop(NEW + 'for j in range(2) { hit(last) }\n' + TASK + '\nfor j in range(2) { last = cell }'),
        'continue':       LAST + loop(NEW + 'hit(last)\n' + TASK + '\nif i == 1 { continue }\nlast = cell'),
        'continue_kept':  LAST + loop(NEW + 'hit(last)\n' + TASK + '\nif i == 0 { last = cell\ncontinue }\nprintln("x")'),
        'break':          LAST + loop(NEW + TASK + '\nlast = cell\nbreak') + '\nhit(last)',
        'in_block':       'if true {\n' + indent(LAST + loop(body), 4) + '\n}',
        'in_lambda':      'val f = func() {\n' + indent(LAST + loop(body), 4) + '\n}\nf()',
        'lambda_in_loop': lam + loop('f()'),
        'lambda_twice':   lam + 'f()\nf()',
        'three_back':     LAST + 'var a = shared Cell(0)\nvar b = shared Cell(0)\n' +
                          loop(NEW + 'hit(b)\n' + TASK + '\nb = a\na = last\nlast = cell', 'for i in range(6)'),
        'if_else':        LAST + loop(NEW + 'hit(last)\n' + TASK + '\nif i > 0 { last = cell } else { last = shared Cell(2) }'),
        'match_value':    LAST + loop(NEW + 'hit(last)\n' + TASK + '\nlast = match i {\n    0 -> cell\n    else -> last\n}'),
        'picked':         LAST + loop(NEW + 'hit(last)\n' + TASK + '\nlast = pick(cell, last)'),
        'field_write':    LAST + loop(NEW + 'last.v += 1\n' + TASK + '\nlast = cell'),
        'list_of_new':    LAST + loop('val l = [shared Cell(0)]\nval cell = l[0]\nhit(last)\n' + TASK + '\nlast = cell'),
        'holder_of_new':  LAST + loop('val h = Holder(shared Cell(0))\nval cell = h.c\nhit(last)\n' + TASK + '\nlast = h.c'),
    }
    bad = {f'shape.{n}': program(s) for n, s in out.items()}
    good = {f'shape.{n}.awaited': program(wait(s)) for n, s in out.items() if n != 'break'}
    # The task that changes the object is a task of the next turn, and what
    # another function starts, keeps or gives back.
    for n, s in {
        'next_task':       LAST + loop(NEW + 'val p = last\nspawn("w") { hit(p) return 0 }\n' + TASK + '\nlast = cell'),
        'next_task_var':   LAST + loop(NEW + 'spawn("w") { hit(last) return 0 }\n' + TASK + '\nlast = cell'),
        'main_reads':      LAST + loop(NEW + 'println("{look(last)}")\nspawn("w") { hit(cell) return 0 }\nlast = cell'),
        'defer_uses':      LAST + loop(NEW + 'defer hit(last)\n' + TASK + '\nlast = cell'),
        'tasks_kept':      LAST + 'var ts: [Task[Int]] = []\n' +
                           loop(NEW + 'hit(last)\nval t = ' + TASK + '\nts.push(t.take())\nlast = cell'),
    }.items():
        bad[f'shape.{n}'] = program(s)
    for n, racing, waiting, text in [
        ('launch', 'launch', 'launch_wait', LAST + loop('hit(last)\nlast = launch()')),
        ('turn_function', 'turn', 'turn_wait', LAST + loop('turn(last)')),
        ('recursion', 'rec', 'rec_wait', 'rec(3, shared Cell(0))'),
        ('service', 'Svc', 'SvcWait', 'var s = Svc()\n' + loop('s.step()')),
        ('service_shared', 'Svc', 'SvcWait', 'val s = shared Svc()\n' + loop('s.step()')),
    ]:
        bad[f'shape.{n}'] = program(text)
        good[f'shape.{n}.awaited'] = program(re.sub(rf'\b{racing}\b', waiting, text))
    good['shape.both_read'] = program(LAST + loop(NEW + 'println("{last.v}")\n' + TASK + '\nlast = cell'))
    good['shape.moved_on'] = program(LAST + loop(NEW + TASK + '\nlast = cell\nlast = shared Cell(4)\nhit(last)'))
    good['shape.moved_first'] = program(LAST + loop(NEW + 'last = shared Cell(1)\nhit(last)\n' + TASK + '\nlast = cell'))
    return bad, good


def types():
    bad, good = {}, {}
    for n, new, read, use in [
        ('list', 'shared [1]', 'c[0]', 'last[0] = i'),
        ('list_grown', 'shared [1]', 'c.len()', 'last.push(i)'),
        ('map', 'shared Map[Int, Int]()', 'c.len()', 'last.put(i, 1)'),
        ('set', 'shared Set[Int]()', 'c.len()', 'last.add(i)'),
        ('generic', 'shared Boxed[Int](1)', 'c.x', 'last.x = i'),
        ('generic_function', 'shared Cell(1)', 'c.v', 'hit(last)'),
        ('node', 'shared Node(null)', 'c.v', 'last.v += 1'),
        ('node_next', 'shared Node(null)', 'c.v', 'val q = last.next\nif q != null { hit_node(q) }'),
    ]:
        keep = {'generic_function': 'last = idt(c)', 'node_next': 'last = shared Node(c)'}.get(n, 'last = c')
        task = 'spawn("t") { println("{%s}") return 0 }' % read
        for name, start, to in [('', task, bad), ('.awaited', f'val t = {task}\nprintln("{{await t}}")', good)]:
            to[f'type.{n}{name}'] = program(
                f'var last = {new}\n' + loop(f'val c = {new}\n{use}\n{start}\n{keep}'))
    return bad, good


def check(ironc, path, mode):
    r = subprocess.run([ironc, 'check', path, f'--borrow-check={mode}'], capture_output=True, text=True, timeout=120)
    text = r.stdout + r.stderr
    return r.returncode, sorted({l[6:11] for l in text.split('\n') if l.startswith('error[')})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    cells = []
    for bad, good in (keeps(), shapes(), types()):
        cells += [('reject', n, p) for n, p in bad.items()] + [('accept', n, p) for n, p in good.items()]
    cells = [c for c in cells if a.k in f'{c[0]}.{c[1]}']
    with tempfile.TemporaryDirectory(prefix='handle_turn_') as tmp:
        where = a.keep or tmp
        os.makedirs(where, exist_ok=True)
        jobs = []
        for want, name, text in cells:
            path = os.path.join(where, f'{want}.{name}.iron')
            with open(path, 'w') as f:
                f.write(text)
            jobs += [(want, name, path, mode) for mode in ('on', 'strict')]

        def one(job):
            want, name, path, mode = job
            rc, codes = check(ironc, path, mode)
            return (rc == 0 if want == 'accept' else rc != 0 and codes == ['E0379']), codes
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            results = list(ex.map(one, jobs))
    wrong = 0
    for (want, name, _, mode), (ok, codes) in zip(jobs, results):
        wrong += not ok
        if a.list or not ok:
            print('ok  ' if ok else 'FAIL', want, name, f'[{mode}]:', ','.join(codes) or 'accepted')
    print(f'handle_turn_matrix{"" if wrong or not cells else " OK"}: {len(jobs) - wrong} of {len(jobs)} answers as '
          f'expected, {len(cells)} programs')
    return 1 if wrong or not cells else 0


if __name__ == '__main__':
    sys.exit(main())
