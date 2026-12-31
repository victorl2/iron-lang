#!/usr/bin/env python3
"""A task whose handle a function given to a method of a list returns (#4127).

SHAPES has the ways the handle comes back (alone or in a
value that holds it, through a second function or a second `map`), BESIDE what
runs while the task does, and TWINS what makes the program correct: the task is
awaited first, the channel has an object of its own, or both sides take one
lock. A racing program must be E0379 or E0380, a correct one accepted.

Usage: returned_handle_matrix.py BUILD_DIR [-j N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       CELL is SHAPE.BESIDE.TWIN, where any part may be `*`, or `more.` and a
       name of MORE. --keep and --tsan
       are those of received_places_matrix.py.
"""
import argparse
import fnmatch
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from received_object_matrix import N, TAKES, indent  # noqa: E402
from received_places_matrix import CH, FIRE, HEAD, tsan  # noqa: E402
from start_lock_matrix import slowly  # noqa: E402

GO = (TAKES['recv'][0].replace('USE', 'return work(a)') +
      f'func see({CH}) -> Int {{\n    val a: shared Acc = ch.recv()\n    return look(a)\n}}\n')
# TASK is the `spawn`, DO what stands beside the tasks, ALL the `await` of every
# handle: `DO` comes first in a racing program and last in an awaited one.
LAM = 'func(i: Int) -> Task[Int] {\n    val t = TASK\n    return t.take()\n}'
EACH = 'for t in js { println("{await t}") }'
NAMED = 'func start(i: Int) -> Task[Int] {\n    val c = gc\n    val t = TASK\n    return t.take()\n}\n'
# name: (declarations, what starts the tasks, what awaits them)
SHAPES = {
    'lambda': ('', f'val js = LIST.map({LAM})', EACH),
    'lambda_val': ('', f'val f = {LAM}\nval js = LIST.map(f)', EACH),
    'named': (NAMED, 'val js = LIST.map(start)', EACH),
    'lambda_calls': (NAMED, 'val js = LIST.map(func(i: Int) -> Task[Int] { return start(i) })', EACH),
    'function_global': (NAMED + 'val FN = start\n', 'val js = LIST.map(FN)', EACH),
    'of_a_param': (NAMED + 'func run(f: func(Int) -> Task[Int]) -> [Task[Int]] { return LIST.map(f) }\n', 'val js = run(start)', EACH),
    'lambda_of_a_param': ('func run(f: func(Int) -> Task[Int]) -> [Task[Int]] { return LIST.map(f) }\n', f'val js = run({LAM})', EACH),
    'list_of_a_callee': (NAMED + 'func all() -> [Task[Int]] { return LIST.map(start) }\n', 'val js = all()', EACH),
    'list_of_a_callee_lambda': (f'func all(c: shared Channel[shared Acc]) -> [Task[Int]] {{\n    var js = LIST.map({LAM})\n    return js.take()\n}}\n'.replace('\n    val t =', '\n        val t =').replace('\n    return t', '\n        return t').replace('\n})', '\n    })'), 'val js = all(c)', EACH),
    'list_of_a_lambda': (NAMED, 'val all = func() -> [Task[Int]] { return LIST.map(start) }\nval js = all()', EACH),
    'in_a_list': ('', 'val jj = LIST.map(func(i: Int) -> [Task[Int]] {\n    val t = TASK\n    var o: [Task[Int]] = []\n    o.push(t.take())\n    return o.take()\n})', 'for js in jj { for t in js { println("{await t}") } }'),
    'map_in_map': (NAMED, 'val jj = [0].map(func(k: Int) -> [Task[Int]] { return LIST.map(start) })', 'for js in jj { for t in js { println("{await t}") } }'),
    'pushed': ('', 'var js: [Task[Int]] = []\nval xs = LIST\nxs.forEach(func(i: Int) {\n    val t = TASK\n    js.push(t.take())\n})', EACH),
    'no_name': (NAMED, None, 'for t in LIST.map(start) { println("{await t}") }'),
    'by_index': (NAMED, 'val js = LIST.map(start)', 'println("{await js[0]}")\nif js.len() > 1 { println("{await js[1]}") }'),
    'through_an_object': (NAMED + 'object Crew {\n    var js: [Task[Int]]\n    init() { self.js = LIST.map(start) }\n    func stop() { for t in self.js { println("{await t}") } }\n}\n', 'var w = Crew()', 'w.stop()'),
    'in_a_loop': (NAMED, 'var jj: [[Task[Int]]] = []\nfor q in range(1) { jj.push(LIST.map(start)) }', 'for js in jj { for t in js { println("{await t}") } }'),
}
# name: (the list, the body of the task, what the code beside it does, two sends?, may they race?)
BESIDE = {
    'writes_read': ('[0]', 'return go(c)', 'println("{peek()}")', 1, True),
    'writes_read_here': ('[0]', 'return go(c)', f'var s = 0\nfor i in range({N}) {{ s += cur.v }}\nprintln("{{s}}")', 1, True),
    # The function reads the object before it starts the task of its element.
    'next_element': ('[0, 1]', 'return go(c)', '', 1, True),
    'reads_written': ('[0]', 'return see(c)', 'println("{fire()}")', 1, True),
    'read_read': ('[0]', 'return see(c)', 'println("{peek()}")', 1, False),
    'two_tasks': ('[0, 1]', 'if i == 0 { return go(c) }\nreturn peek()', '', 1, True),
    'two_tasks_late': ('[0, 1]', 'if i == 0 { return peek() }\nreturn go(c)', '', 1, True),
    'two_tasks_read': ('[0, 1]', 'if i == 0 { return see(c) }\nreturn peek()', '', 1, False),
    'two_tasks_take': ('[0, 1]', 'return go(c)', '', 2, False),
}
# name: (before the use, the object on the channel, awaited before the use?, a race?)
# `made in`: the lock is one that the task, or the function around it, makes for itself.
TWINS = {
    'race': ('', 'cur', False, True),
    'lock_made_in_the_task': ('val m = shared Mutex(0)\nval k = m.lock()', 'cur', False, True),
    'lock_made_in_the_function': ('val k = m.lock()', 'cur', False, True),
    'awaited': ('', 'cur', True, False),
    'own_object': ('', 'shared Acc(1)', False, False),
    'one_lock': ('val k = m.lock()', 'cur', False, False),
}


INL = ('func inl(l: shared Mutex[shared Acc]) -> Int {\n    val g = l.lock()\n    return work(g.get())\n}\n'
       'func hold(l: shared Mutex[shared Acc]) -> Task[Int] {\n    val t = spawn("t") { return inl(l) }\n    return t.take()\n}\n')
RUN = 'func run(c: shared Channel[shared Acc]%s) -> [Task[Int]] {\n    return [0, 1].map(func(i: Int) -> Task[Int] {\n        %s\n        val t = spawn("t") { return %s }\n        return t.take()\n    })\n}\n'
SENT = 'val c = shared Channel[shared Acc](8)\nc.send(cur)\nc.send(shared Acc(2))\n'
STEP = 'func(f: func() -> Int) -> Task[Int] {\n    println("{f()}")\n    val t = spawn("t") { return go(c) }\n    return t.take()\n}'
ONE = 'val js = [0].map(func(i: Int) -> Task[Int] { return hold(l) })\n'
TWO = ONE.replace('[0]', '[0, 1]')
# Programs outside the table. name: (declarations, the body of main, does it race?)
MORE = {
    # The channel, or a function, is a parameter of the function around the lambda.
    'param.channel': (RUN % ('', 'println("{peek()}")', 'go(c)'), SENT + 'val js = run(c)\n' + EACH, True),
    'param.channel_own': (RUN % ('', 'println("{peek()}")', 'go(c)'), SENT.replace('cur', 'shared Acc(1)') + 'val js = run(c)\n' + EACH, False),
    'param.lock_of_the_element': (RUN % ('', 'val m = shared Mutex(0)\n        if true {\n            val k = m.lock()\n            println("{peek()}")\n        }', 'go(c)'),
                                  SENT + 'val js = run(c)\n' + EACH, True),
    'param.function': (RUN % (', f: func() -> Int', 'println("{f()}")', 'go(c)'), SENT + 'val js = run(c, peek)\n' + EACH, True),
    'param.function_of_the_task': (RUN % (', f: threadsafe func() -> Int', 'println("{peek()}")', 'f()'),
                                   SENT + 'val js = run(c, func() -> Int { return go(c) })\n' + EACH, True),
    'param.beside': (RUN % ('', '', 'go(c)'), SENT + 'val js = run(c)\nprintln("{peek()}")\n' + EACH, True),
    'param.awaited_there': ('func run(c: shared Channel[shared Acc]) {\n    val js = [0].map(func(i: Int) -> Task[Int] {\n        val t = spawn("t") { return go(c) }\n        return t.take()\n    })\n    for t in js { println("{await t}") }\n}\n',
                            SENT + 'run(c)\nprintln("{peek()}")', False),
    # The elements are functions.
    'functions.lambda': ('', SENT + f'val js = [peek, peek].map({STEP})\n' + EACH, True),
    'functions.named': ('val c = shared Channel[shared Acc](8)\n' + STEP.replace('func(f', 'func step(f', 1) + '\n', SENT.split('\n', 1)[1] + 'val js = [peek, peek].map(step)\n' + EACH, True),
    # The object of the global is in a lock that `main` made.
    'lock.one_task': (INL, 'val l = shared Mutex(cur)\n' + ONE + EACH, False),
    'lock.two_tasks': (INL, 'val l = shared Mutex(cur)\n' + TWO + EACH, False),
    'lock.beside': (INL, 'val l = shared Mutex(cur)\n' + ONE + 'println("{inl(l)}")\n' + EACH, False),
    'lock.two_locks': (INL, 'val l = shared Mutex(cur)\nval l2 = shared Mutex(cur)\n' + ONE + 'println("{inl(l2)}")\n' + EACH, True),
    'lock.of_the_element': (INL, TWO.replace('{ return', '{\n    val l = shared Mutex(cur)\n    return').replace(' })', '\n})') + EACH, True),
    'lock.not_taken': (INL, 'val l = shared Mutex(cur)\n' + ONE + 'println("{peek()}")\n' + EACH, True),
    'lock.not_taken_before': (INL, 'val l = shared Mutex(cur)\n' + TWO.replace('{ return', '{\n    println("{peek()}")\n    return').replace(' })', '\n})') + EACH, True),
    'lock.of_a_round': (INL, 'var jj: [[Task[Int]]] = []\nfor q in range(2) {\n    val l = shared Mutex(cur)\n    println("{inl(l)}")\n    jj.push([0].map(func(i: Int) -> Task[Int] { return hold(l) }))\n}\nfor js in jj { for t in js { println("{await t}") } }', True),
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
    for shape, (decls, start, ends) in SHAPES.items():
        for beside, (over, body, use, sends, conflict) in BESIDE.items():
            for twin, (lock, sent, first, race) in TWINS.items():
                if not conflict and twin != 'race' or first and not use:
                    continue
                if start is None and not (first or not use):
                    continue
                # (A global written by its name beside a task is E0380 whatever is on the channel.)
                if beside == 'reads_written' and not race and not first:
                    continue
                made = twin == 'lock_made_in_the_function'
                if made and use:
                    continue
                do = 'if true {\n' + indent(lock) + '    ' + use.replace('\n', '\n    ') + '\n}' if lock and use else use
                main = (('val c = gc\n' if 'gc' in decls else 'val c = shared Channel[shared Acc](8)\n') + (f'c.send({sent})\n' + ('c.send(shared Acc(2))\n' if beside == 'next_element' else '') if sends == 1 else 'c.send(shared Acc(1))\nc.send(shared Acc(2))\n') +
                        '\n'.join(filter(None, [start, ends, do] if first else [start, do, ends])))
                text = HEAD + (FIRE if 'fire()' in use else '') + GO + ('val gc = shared Channel[shared Acc](8)\n' if 'gc' in decls else '') + \
                    ('val m = Mutex(0)\n' if twin == 'one_lock' else '') + decls + '@@' + main
                task = 'spawn("t") {\n' + (indent(lock) if lock else '') + indent(body).rstrip('\n') + '\n}'
                if made:
                    text = text.replace('val t = TASK', 'val m = shared Mutex(0)\n        val t = TASK' if shape == 'list_of_a_callee_lambda' else 'val m = shared Mutex(0)\n    val t = TASK')
                if beside == 'next_element':
                    text = put(text, 'val t = TASK', 'if true {\n' + (indent(lock) if twin == 'one_lock' else '') + '    println("{peek()}")\n}\nval t = TA@K').replace('TA@K', 'TASK')
                text = put(put(text, 'TASK', task), 'LIST', over)
                d, b = text.split('@@')
                full = d + 'func main() {\n' + indent(b) + '}\n'
                out[f'{shape}.{beside}.{twin}'] = ('\n'.join(ln for ln in full.split('\n') if ln.strip()) + '\n', conflict and race)
    for name, (decls, body, race) in MORE.items():
        text = HEAD + GO + decls + 'func main() {\n' + indent(body) + '}\n'
        out['more.' + name] = ('\n'.join(ln for ln in text.split('\n') if ln.strip()) + '\n', race)
    return out


# Refused though correct: patterns, each with its reason.
OVER = (
    # An `await` ends the task for the caller only where a `for` takes the handle out of
    # the list that `map` returned, in the function that calls `map`.
    *(f'{shape}.*.awaited' for shape in SHAPES if shape not in ('lambda', 'lambda_val', 'named', 'lambda_calls', 'function_global', 'no_name')),
    # `c.send(cur)`, then `cur` used by its name in the same function: compared by type.
    '*.writes_read_here.awaited', '*.writes_read_here.one_lock',
    # What is on a global channel, or on one that a `val` of a lambda has, is not followed.
    *(f'{shape}.*.own_object' for shape, (decls, _, _) in SHAPES.items() if 'gc' in decls or shape == 'lambda_val'),
    # The summary of a function that is given by its name has no locks, nor has a
    # lambda's that goes through a parameter.
    *(f'{shape}.{beside}.one_lock' for shape, (decls, _, _) in SHAPES.items() for beside in ('two_tasks*', 'next_element')
      if 'gc' in decls or shape == 'lambda_of_a_param'),
)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--modes', default='on,strict')
    ap.add_argument('--keep')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('cells', nargs='*')
    args = ap.parse_intermixed_args()
    ironc = os.path.join(os.path.abspath(args.build), 'ironc')
    todo = {n: c for n, c in cells().items() if not args.cells or any(fnmatch.fnmatch(n, p) for p in args.cells)}
    if args.tsan:
        todo = {n: (slowly(text), race) for n, (text, race) in todo.items()}
    with tempfile.TemporaryDirectory() as tmp:
        where = args.keep or tmp
        os.makedirs(where, exist_ok=True)

        def check(item):
            name, (text, races) = item
            path = os.path.join(where, ('bad_' if races else 'ok_') + name.replace('.', '-') + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            if args.tsan:
                said = tsan(os.path.join(os.path.abspath(args.build), 'iron'), path, races)
                return [f'{name}: {said}'] if said else []
            must = races or any(fnmatch.fnmatch(name, p) for p in OVER)
            wrong = []
            for mode in args.modes.split(','):
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True, timeout=120)
                said = r.stdout + r.stderr
                if not (('error[E0379]' in said or 'error[E0380]' in said) if must else r.returncode == 0):
                    wrong.append(f'{name} ({mode}): expected {"E0379" if must else "accepted"}, exit {r.returncode}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as pool:
            bad = [w for ws in pool.map(check, todo.items()) for w in ws]
    for w in bad:
        print(w)
    print(f'{len(todo)} programs, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
