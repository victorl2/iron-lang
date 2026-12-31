#!/usr/bin/env python3
"""Two runs of one task at once, where one takes an object out of a channel and
the other uses it as a global's (#4048).

STARTS has the ways to start the task again while an earlier run of it may be
going, USES what the two runs do, and TWINS what makes the program correct: each
run is over before the next starts, the channel has an object of its own, or both
runs take one lock. A lock that the task or the round makes is none (`race`). A
racing program must be E0379 or E0380, a correct one accepted.

Usage: spawn_runs_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       As start_lock_matrix.py, whose helpers it uses.
"""
import argparse
import fnmatch
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from received_object_matrix import indent  # noqa: E402
from received_places_matrix import tsan  # noqa: E402
from start_lock_matrix import CH, FIRE, HEAD, N, slowly  # noqa: E402

MORE_HEAD = f'''func lend(ch: shared Channel[shared Acc]) -> Int {{ return go(ch) }}
func step(ch: shared Channel[shared Acc], i: Int) -> Int {{
    if i == 0 {{ return go(ch) }}
    return peek()
}}
object Desk {{
    val ch: shared Channel[shared Acc]
    init(ch: shared Channel[shared Acc]) {{ self.ch = ch }}
    func take() -> Int {{ return go(self.ch) }}
}}
func held(b: shared Mutex[shared Acc]) -> Int {{
    val z = b.lock()
    return work(z.get())
}}
func look_held(b: shared Mutex[shared Acc]) -> Int {{
    val z = b.lock()
    return look(z.get())
}}
'''
# name: (what run 0 does, what run 1 does, may they race?)
USES = {
    'writes_reads': ('return go(c)', 'return peek()', True),
    'reads_writes': ('return see(c)', 'return fire()', True),
    'second_takes': ('return peek()', 'return go(c)', True),
    'deeper': ('return lend(c)', 'return peek()', True),
    'one_callee': ('return step(c, i)', 'return step(c, i)', True),
    'by_name': ('val a: shared Acc = c.recv()\nreturn work(a)', 'return peek()', True),
    'by_name_here': (f'val a: shared Acc = c.recv()\nfor i in range({N}) {{ a.v += 1 }}\nreturn a.v', 'return peek()', True),
    'other_name': ('return go(c)', 'val o = cur\nreturn look(o)', True),
    'by_method': ('var d = Desk(c)\nreturn d.take()', 'return peek()', True),
    'by_lambda': ('val f = func() -> Int { return go(c) }\nreturn f()', 'return peek()', True),
    # `bk` is a lock that `main` made around the object.
    'out_of_a_lock': ('val z = bk.lock()\nreturn work(z.get())', 'return peek()', True),
    'out_of_a_lock_in_place': ('bk.lock().get().v += 1\nreturn held(bk)', 'return peek()', True),
    'out_of_a_lock_in_a_callee': ('return held(bk)', 'return peek()', True),
    'under_its_lock': ('return held(bk)', 'return look_held(bk)', False),
    'under_its_lock_here': ('val z = bk.lock()\nreturn work(z.get())', 'val z = bk.lock()\nreturn look(z.get())', False),
    'under_its_lock_in_place': ('bk.lock().get().v += 1\nreturn 0', 'return look_held(bk)', False),
    'both_read': ('return see(c)', 'return peek()', False),
    'both_take': ('return go(c)', 'return go(c)', False),
}
JS = 'var js: [Task[Int]] = []\n'
END = '\nfor t in js { println("{await t}") }'
TASK = 'spawn("t") {\n    LOCK\n    if i == 0 {\n        ZERO\n    }\n    ONE\n}'
# name: (declarations, the body of main after the send, the same awaited in its
# round or None). TASK is the spawn.
BG = f'func bg({CH.replace("ch:", "c:")}, i: Int) -> Task[Int] {{\n    val w = TASK1\n    return w.take()\n}}\n'
STARTS = {
    'for': ('', JS + 'for i in range(2) {\n    MAKE\n    val t = TASK1\n    js.push(t.take())\n}' + END,
            'for i in range(2) {\n    MAKE\n    val t = TASK1\n    println("{await t}")\n}'),
    'while': ('', JS + 'var n = 0\nwhile n < 2 {\n    val i = n\n    MAKE\n    val t = TASK1\n    js.push(t.take())\n    n += 1\n}' + END,
              'var n = 0\nwhile n < 2 {\n    val i = n\n    MAKE\n    val t = TASK1\n    println("{await t}")\n    n += 1\n}'),
    'outer_loop': ('', JS + 'for i in range(2) {\n    for q in range(1) {\n        MAKE\n        val t = TASK2\n        js.push(t.take())\n    }\n}' + END,
                   'for i in range(2) {\n    for q in range(1) {\n        MAKE\n        val t = TASK2\n        println("{await t}")\n    }\n}'),
    'handle_ends': ('', None, 'for i in range(2) {\n    MAKE\n    val t = TASK1\n    println("up")\n}'),
    # The handle is a `var`, which ends in its round, or which another task or a lambda has.
    'var_handle': ('', JS + 'for i in range(2) {\n    MAKE\n    var t = TASK1\n    val g = spawn("g") { return await t }\n    js.push(g.take())\n}' + END,
                   'for i in range(2) {\n    MAKE\n    var t = TASK1\n    println("up")\n}'),
    'var_handle_of_a_lambda': ('', 'var fs: [func() -> Int] = []\nfor i in range(2) {\n    MAKE\n    var t = TASK1\n    fs.push(func() -> Int { return await t })\n}\nfor f in fs { println("{f()}") }', None),
    'lambda_twice': ('', 'val start = func(i: Int) -> Task[Int] {\n    MAKE\n    val t = TASK1\n    return t.take()\n}\nval a1 = start(0)\nval a2 = start(1)\nprintln("{await a1} {await a2}")',
                     'val start = func(i: Int) -> Task[Int] {\n    MAKE\n    val t = TASK1\n    return t.take()\n}\nval a1 = start(0)\nprintln("{await a1}")\nval a2 = start(1)\nprintln("{await a2}")'),
    'lambda_in_loop': ('', JS + 'val start = func(i: Int) -> Task[Int] {\n    MAKE\n    val t = TASK1\n    return t.take()\n}\nfor i in range(2) { js.push(start(i)) }' + END, None),
    'callee_in_loop': (BG, JS + 'for i in range(2) { js.push(bg(c, i)) }' + END,
                       'for i in range(2) {\n    val t = bg(c, i)\n    println("{await t}")\n}'),
    'callee_twice': (BG, 'val a1 = bg(c, 0)\nval a2 = bg(c, 1)\nprintln("{await a1} {await a2}")',
                     'val a1 = bg(c, 0)\nprintln("{await a1}")\nval a2 = bg(c, 1)\nprintln("{await a2}")'),
    'loop_in_callee': (f'func all({CH.replace("ch:", "c:")}) {{\n    var js: [Task[Int]] = []\n    for i in range(2) {{\n        MAKE\n        val t = TASK2\n        js.push(t.take())\n    }}\n    for t in js {{ println("{{await t}}") }}\n}}\n',
                       'all(c)',
                       None),
    'in_a_task': ('', JS + 'for i in range(2) {\n    val t = spawn("o") {\n        MAKE\n        val u = TASK2\n        return await u\n    }\n    js.push(t.take())\n}' + END, None),
    'loop_in_a_task': ('', 'val o = spawn("o") {\n    var js: [Task[Int]] = []\n    for i in range(2) {\n        MAKE\n        val t = TASK2\n        js.push(t.take())\n    }\n    for t in js { println("{await t}") }\n}\nawait o', None),
}
# name: (a lock before the loop, MAKE, LOCK, declarations, object, awaited?, a race?)
NEW = 'val m = shared Mutex(0)'
TAKE = 'val k = m.lock()'
TWINS = {
    'race': ('', '', '', '', 'cur', False, True),
    'own_lock_of_the_task': ('', '', NEW + '\n' + TAKE, '', 'cur', False, True),
    'lock_of_the_round': ('', NEW, TAKE, '', 'cur', False, True),
    'awaited': ('', '', '', '', 'cur', True, False),
    'own_object': ('', '', '', '', 'shared Acc(1)', False, False),
    'one_lock': (NEW, '', TAKE, '', 'cur', False, False),
    'lock_global': ('', '', TAKE, 'val m = Mutex(0)\n', 'cur', False, False),
}


def put(text, name, value):
    """`value` in the place of `name`, with the indentation it has there."""
    while name in text:
        at = text.find(name)
        line = text[text.rfind('\n', 0, at) + 1:at]
        pad = line[:len(line) - len(line.lstrip())]
        text = text[:at] + value.replace('\n', '\n' + pad) + text[at + len(name):]
    return text


def cells():
    out = {}
    for start, (decls, body, awaited) in STARTS.items():
        for use, (zero, one, conflict) in USES.items():
            for twin, (before, make, lock, more, sent, ends, race) in TWINS.items():
                if not conflict and twin != 'race' or (awaited if ends else body) is None:
                    continue
                # (A task that writes a global by its name is E0380 whatever orders it.)
                if use == 'reads_writes' and not race:
                    continue
                locked = 'bk' in zero
                if locked and 'callee' in start:
                    continue
                # (The callee has no name of a lock of `main`, and no round.)
                if 'callee' in start and twin == 'one_lock' or 'callee_' in start and twin == 'lock_of_the_round':
                    continue
                text = decls + '@@' + (awaited if ends else body)
                for name in ('TASK1', 'TASK2'):
                    text = put(text, name, TASK)
                for name, value in (('MAKE', make), ('LOCK', lock), ('ZERO', zero), ('ONE', one)):
                    text = put(text, name, value)
                d, b = text.split('@@')
                sends = 2 if use == 'both_take' else 1
                full = HEAD + (FIRE if 'fire()' in one else '') + MORE_HEAD + more + d + 'func main() {\n' + indent(
                    'val c = shared Channel[shared Acc](8)\n' + (f'val bk = shared Mutex({sent})\n' if locked else '') + ('' if locked else f'c.send({sent})\n' if sends == 1 else 'c.send(shared Acc(1))\nc.send(shared Acc(2))\n')
                    + (before + '\n' if before else '') + b) + '}\n'
                out[f'{start}.{use}.{twin}'] = ('\n'.join(ln for ln in full.split('\n') if ln.strip()) + '\n', conflict and race)
    return out


# Refused though correct: patterns, each with its reason.
OVER = (
    # A lock taken around the call of a lambda is not known to be held in its body.
    '*.by_lambda.one_lock', '*.by_lambda.lock_global',
    # What a lambda captures is not known to be an object of its own beside a second name of a global.
    'lambda_*.other_name.own_object',
    # Two calls of a lambda, under one lock of the function that is around the object.
    *(f'lambda_twice.out_of_a_lock{how}.{twin}' for how in ('', '_in_place', '_in_a_callee') for twin in ('one_lock', 'lock_global')),
    'lambda_twice.under_its_lock*', 'lambda_in_loop.under_its_lock_in_place.race',
    # `c.send(cur)`, then an object of its type taken by a name, or a second name of `cur`: compared by type.
    *(f'{at}.{use}.{twin}' for at in STARTS if 'callee' not in at for use in ('by_name', 'by_name_here', 'other_name')
      for twin in ('awaited', 'one_lock', 'lock_global')),
    *(f'{at}.{use}.{twin}' for at in ('callee_in_loop', 'loop_in_callee') for use in ('by_name', 'by_name_here')
      for twin in ('own_object', 'lock_global')),
    # A lock global that a function takes is not in what its caller knows of the task it hands back.
    'callee_twice.*.lock_global',
)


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
    if args.tsan:
        todo = {n: (slowly(text), race) for n, (text, race) in todo.items()}
    part, parts = (int(x) for x in args.part.split('/'))
    todo = dict(list(todo.items())[part - 1::parts])
    checks = [0]
    with tempfile.TemporaryDirectory() as tmp:
        def check(item):
            name, (text, races) = item
            path = os.path.join(args.keep or tmp, ('bad_' if races else 'ok_') + name.replace('.', '_') + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            if args.tsan:
                said = tsan(os.path.join(os.path.abspath(args.build), 'iron'), path, races)
                checks[0] += 1
                return [f'{name}: {said}'] if said else []
            must = races or any(fnmatch.fnmatch(name, p) for p in OVER)
            wrong = []
            for mode in args.modes.split(','):
                checks[0] += 1
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True, timeout=120)
                said = r.stdout + r.stderr
                if not (('error[E0379]' in said or 'error[E0380]' in said) if must else r.returncode == 0):
                    wrong.append(f'{name} ({mode}): expected {"E0379" if must else "accepted"}, exit {r.returncode}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as pool:
            bad = [w for ws in pool.map(check, todo.items()) for w in ws]
    for w in bad:
        print(w)
    print(f'{len(todo)} programs, {checks[0]} checks, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
