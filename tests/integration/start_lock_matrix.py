#!/usr/bin/env python3
"""A lock that both sides take and that orders nothing (#4028).

Two families. In the first the lock is held only while a call starts a task,
which runs on when the guard has ended: a way to start it (WAYS), what stands on
the other side of the lock (PLACES), and what the two do (USES). In the second
each round of a loop makes the lock anew, and the task of one round runs beside
the code of the next: LOOPS by the same uses. Each program has a twin that is
correct (TWINS, SAME): the task is over under the guard, takes the lock itself, or has an
object of its own; the lock is made before the loop, or the task awaited in its
round. A racing program must be E0379 or E0380, a correct one accepted.

Usage: start_lock_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       CELL is the name of a program, where any part may be `*`. --keep writes
       every program there, racing ones as bad_*.iron and the others as
       ok_*.iron. --tsan builds each with the checker off and runs it under
       ThreadSanitizer instead, which must report the racing ones and nothing
       else.
"""
import argparse
import fnmatch
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from received_object_matrix import indent  # noqa: E402
from received_places_matrix import tsan  # noqa: E402

N = 20000
HEAD = f'''object Acc {{
    var v: Int
    init(v: Int) {{ self.v = v }}
}}
var cur = shared Acc(1)
func peek() -> Int {{
    var s = 0
    for i in range({N}) {{ s += cur.v }}
    return s
}}
func work(a: shared Acc) -> Int {{
    for i in range({N}) {{ a.v += 1 }}
    return a.v
}}
func look(a: shared Acc) -> Int {{
    var s = 0
    for i in range({N}) {{ s += a.v }}
    return s
}}
func busy() {{
    var s = 0
    for i in range(4000) {{ s += i }}
    if s < 0 {{ println("no") }}
}}
func put(ch: shared Channel[shared Acc], a: shared Acc) {{ ch.send(a) }}
func go(ch: shared Channel[shared Acc]) -> Int {{
    val a: shared Acc = ch.recv()
    return work(a)
}}
func later(ch: shared Channel[shared Acc], i: Int) -> Int {{
    if i == 1 {{ return go(ch) }}
    return 0
}}
func see(ch: shared Channel[shared Acc]) -> Int {{
    val a: shared Acc = ch.recv()
    return look(a)
}}
'''
FIRE = f'''func fire() -> Int {{
    for i in range({N}) {{ cur.v += 1 }}
    return 1
}}
'''
CH = 'ch: shared Channel[shared Acc]'
# What the task that is left running does with `ch` and `a`, and what the other
# side does; is one of them a write?
USES = {
    'takes_writes': ('go(ch)', 'peek()', True),
    'takes_reads': ('see(ch)', 'fire()', True),
    'global_reads': ('peek()', 'go(c)', True),
    'none_writes': ('see(ch)', 'peek()', False),
}
# (A task that writes a global by its name is E0380 whatever lock it takes.)
IN_CODE = ('code_after', 'left_by_a_task')
# name: (declarations, the call under the lock). LEFT is what the task does; END
# is what the function does with the task's handle `w`.
P = f'{CH}, l: shared Mutex[Int]'
BG = f'func bg({P}) {{\n    val w = spawn("w") {{\n        LOCK\n        println("{{LEFT}}")\n    }}\n    END\n}}\n'
BGS = f'func bg({P}) {{\n    spawn("w") {{\n        LOCK\n        println("{{LEFT}}")\n    }}\n}}\n'
RET = f'func bg({P}) -> Task[Int] {{\n    val w = spawn("w") {{\n        LOCK\n        return LEFT\n    }}\n    return w.take()\n}}\n'
WAYS = {
    'callee': (BGS, 'bg(c, m)'),
    'deeper': (BGS + f'func bg2({P}) {{ bg(ch, l) }}\n', 'bg2(c, m)'),
    'method': (f'object Crew {{\n    val n: Int\n    init() {{ self.n = 1 }}\n    func bg({P}) {{\n        spawn("w") {{\n            LOCK\n            println("{{LEFT}}")\n        }}\n    }}\n}}\n', 'var w8 = Crew()\nw8.bg(c, m)'),
    'service': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    val l: shared Mutex[Int]\n    init({P}) {{\n        self.ch = ch\n        self.l = l\n    }}\n    func bg() {{\n        val ch = self.ch\n        val l = self.l\n        spawn("w") {{\n            LOCK\n            println("{{LEFT}}")\n        }}\n    }}\n}}\n', 'var s = Srv(c, m)\ns.bg()'),
    'lambda': ('', 'val ch = c\nval f = func() {\n    spawn("w") {\n        LOCK\n        println("{LEFT}")\n    }\n}\nf()'),
    'function_value': (BGS, 'val f = bg\nf(c, m)'),
    'given_function': (BGS + f'func run(f: func(shared Channel[shared Acc], shared Mutex[Int]) -> Void, {P}) {{ f(ch, l) }}\n', 'run(bg, c, m)'),
    'interface': (f'interface Starts {{\n    func bg({P})\n}}\nobject S1 impl Starts {{\n    val k: Int\n    init() {{ self.k = 1 }}\n    func bg({P}) {{\n        spawn("w") {{\n            LOCK\n            println("{{LEFT}}")\n        }}\n    }}\n}}\nfunc pick() -> Starts {{ return S1() }}\n', 'var p = pick()\np.bg(c, m)'),
    'in_place': ('', 'val ch = c\nspawn("w") {\n    LOCK\n    println("{LEFT}")\n}'),
    'handed_back': (RET, 'ws.push(bg(c, m))'),
    'handed_val': (RET, 'val w = bg(c, m)'),
    'handle_ends': (RET, 'val w = bg(c, m)'),
    'handle_dropped': (RET, 'bg(c, m)'),
    'in_a_list': (f'func bg({P}, var out: [Task[Int]]) {{\n    val w = spawn("w") {{\n        LOCK\n        return LEFT\n    }}\n    out.push(w.take())\n}}\n', 'bg(c, m, ws)'),
}
TAKE = 'val k = m.lock()'
# name: the body of main after SEND. CALL is the call that leaves the task.
PLACES = {
    'task_before': 'val t = spawn("t") {\n    val k = m.lock()\n    return OTHER\n}\nif true {\n    val k = m.lock()\n    CALL\n}\nprintln("{await t}")',
    'callee_task_before': 'val t = other(m, c)\nif true {\n    val k = m.lock()\n    CALL\n}\nprintln("{await t}")',
    'code_after': 'if true {\n    val k = m.lock()\n    CALL\n}\nif true {\n    val k = m.lock()\n    println("{OTHER}")\n}',
    'left_by_a_task': 'val t = spawn("s") {\n    val k = m.lock()\n    CALL\n}\nbusy()\nif true {\n    val k = m.lock()\n    println("{OTHER}")\n}\nawait t',
    'under_a_lambda': 'val main_part = func() {\n    val t = spawn("t") {\n        val k = m.lock()\n        return OTHER\n    }\n    if true {\n        val k = m.lock()\n        CALL\n    }\n    println("{await t}")\n}\nmain_part()',
    'turns': 'for i in range(2) parallel {\n    val k = m.lock()\n    if i == 0 {\n        CALL\n    } else { println("{OTHER}") }\n}',
}
OTHER_DECL = 'func other(m: shared Mutex[Int], c: shared Channel[shared Acc]) -> Task[Int] {\n    val w = spawn("o") {\n        val k = m.lock()\n        return OTHER\n    }\n    return w.take()\n}\n'
# The twins, by the lock the task takes, what the function does with its handle,
# and the object: is it still a race?
TWINS = {
    'race': ('', False, 'cur', True),
    'over': ('', True, 'cur', False),
    'takes_it': ('val z = l.lock()', False, 'cur', False),
    'own': ('', False, 'shared Acc(1)', False),
}
# A loop whose rounds make the lock. MAKE is `val m = ..`, LEFT the use of the task.
LOOPS = {
    'for': 'for i in range(2) {\n    MAKE\n    val t = spawn("t") {\n        val k = m.lock()\n        if i == 0 { return LEFT }\n        return 0\n    }\n    if true {\n        val k = m.lock()\n        println("{OTHER}")\n    }\n    js.push(t.take())\n}',
    'while': 'var i = 0\nwhile i < 2 {\n    MAKE\n    val at = i\n    val t = spawn("t") {\n        val k = m.lock()\n        if at == 0 { return LEFT }\n        return 0\n    }\n    if true {\n        val k = m.lock()\n        println("{OTHER}")\n    }\n    js.push(t.take())\n    i += 1\n}',
    'for_deeper': 'for i in range(2) {\n    MAKE\n    if true {\n        val t = spawn("t") {\n            val k = m.lock()\n            if i == 0 { return LEFT }\n            return 0\n        }\n        js.push(t.take())\n    }\n    for q in range(1) {\n        val k = m.lock()\n        println("{OTHER}")\n    }\n}',
    'lambda_of_a_round': 'for i in range(2) {\n    MAKE\n    val t = spawn("t") {\n        val k = m.lock()\n        if i == 0 { return LEFT }\n        return 0\n    }\n    val f = func() {\n        val k = m.lock()\n        println("{OTHER}")\n    }\n    f()\n    js.push(t.take())\n}',
    'round_is_a_lambda': 'val round = func(i: Int) -> Task[Int] {\n    MAKE\n    val t = spawn("t") {\n        val k = m.lock()\n        if i == 0 { return LEFT }\n        return 0\n    }\n    if true {\n        val k = m.lock()\n        println("{OTHER}")\n    }\n    return t.take()\n}\njs.push(round(0))\njs.push(round(1))',
    'task_of_the_next': 'for i in range(2) {\n    MAKE\n    val t = spawn("t") {\n        val k = m.lock()\n        if i == 0 { return LEFT }\n        return OTHER\n    }\n    js.push(t.take())\n}',
    'other_task': 'for i in range(2) {\n    MAKE\n    val t = spawn("t") {\n        val k = m.lock()\n        if i == 0 { return LEFT }\n        return 0\n    }\n    val o = spawn("o") {\n        val k = m.lock()\n        return OTHER\n    }\n    js.push(t.take())\n    js.push(o.take())\n}',
    'round_is_a_function': 'round(0, c, js)\nround(1, c, js)',
}
ROUND = f'func round(i: Int, {CH}, var js: [Task[Int]]) {{\n    MAKE\n    val t = spawn("t") {{\n        val k = m.lock()\n        if i == 0 {{ return LEFT }}\n        return 0\n    }}\n    if true {{\n        val k = m.lock()\n        println("{{OTHER}}")\n    }}\n    js.push(t.take())\n}}\n'
NEW = 'val m = shared Mutex(0)'
# How the lock of a round comes to be: (before the loop, MAKE, one lock?).
MAKES = {
    'new': ('', NEW, False),
    'made_by_a_callee': ('', 'val m = make()', False),
    'of_a_list': ('val ms = [shared Mutex(0), shared Mutex(0)]', 'val m = ms[i]', False),
    'before': (NEW, '', True),
    'global': ('', '', True),
}
AWAIT = 'js.push(t.take())'


def program(decls, main, left, other, sent):
    text = HEAD + (FIRE if 'fire()' in left + other else '') + decls + 'func main() {\n' + indent(
        f'val c = shared Channel[shared Acc](8)\n'
        + ('c.send(SENT)\n' if any(f in left + other for f in ('go(', 'see(', 'later(')) else '') + main) + '}\n'
    # (The other task comes late to the lock: the first to take it would often be
    # ordered before the call that starts the second.)
    text = re.sub(r'( *)(val \w+ = spawn\("[to]"\) \{\n)', r'\1\2\1    busy()\n', text)
    return text.replace('SENT', sent).replace('LEFT', left).replace('OTHER', other)


def cells():
    out = {}
    for use, (left, other, conflict) in USES.items():
        for way, (decls, call) in WAYS.items():
            for place, body in PLACES.items():
                for twin, (lock, ends, sent, race) in TWINS.items():
                    if not conflict and twin != 'race':
                        continue
                    if 'fire' in other and place not in IN_CODE:
                        continue
                    if way in ('handed_back', 'in_a_list') and place in ('left_by_a_task', 'turns'):
                        continue    # (the list is the caller's)
                    if twin == 'own' and 'peek' in left and False:
                        continue    # (it names the global itself)
                    if way in ('handed_back', 'in_a_list') and place == 'under_a_lambda':
                        continue
                    d = decls + (OTHER_DECL if 'other(m, c)' in body else '')
                    text = call.replace('LOCK', lock.replace('l.', 'm.'))
                    if ends:
                        if way == 'handed_val':
                            text += '\nprintln("{await w}")'
                        elif way in ('handle_ends', 'handle_dropped'):
                            pass
                        elif way in ('handed_back', 'in_a_list'):
                            text += '\nprintln("{await ws[0]}")'
                        else:
                            for of in ('d', 'text'):
                                s = d if of == 'd' else text
                                at = s.find('spawn("w")')
                                if at < 0:
                                    continue
                                pad = s[s.rfind('\n', 0, at) + 1:at]
                                end = s.find('\n' + pad + '}', at) + len('\n' + pad + '}')
                                s = s[:at] + 'val w = ' + s[at:end] + '\n' + pad + 'await w' + s[end:]
                                if of == 'd':
                                    d = s
                                else:
                                    text = s
                    if way in ('handed_val', 'handle_ends', 'handle_dropped') and not ends:
                        continue
                    at = body.find('CALL')
                    pad = body[body.rfind('\n', 0, at) + 1:at]
                    b = body.replace('CALL', text.replace('\n', '\n' + pad))
                    if 'ws' in text:
                        b = 'var ws: [Task[Int]] = []\n' + b
                        if not ends:
                            b += '\nfor w in ws { println("{await w}") }'
                    b = NEW + '\n' + b
                    full = program(d, b, left, other, sent).replace('        LOCK\n', '        ' + lock + '\n' if lock else '')
                    full = '\n'.join(ln for ln in full.replace('LOCK', lock).split('\n') if ln.strip()) + '\n'
                    out[f'start.{way}.{place}.{use}.{twin}'] = (full, race and conflict)
        for loop, body in LOOPS.items():
            for make, (before, inside, one) in MAKES.items():
                for twin in ('race', 'in_round', 'own'):
                    if (not conflict or one) and twin != 'race' or twin == 'own' and 'peek' in left and False:
                        continue
                    if 'fire' in other and loop in ('task_of_the_next', 'other_task'):
                        continue
                    if loop == 'round_is_a_lambda' and (twin == 'in_round' or make == 'of_a_list'):
                        continue
                    if loop == 'round_is_a_function' and make in ('before', 'of_a_list'):
                        continue
                    if loop == 'round_is_a_function' and twin == 'in_round':
                        continue
                    d = 'func make() -> shared Mutex[Int] { return shared Mutex(0) }\n' if 'make()' in inside else ''
                    d += 'val m = shared Mutex(0)\n' if make == 'global' else ''
                    d += ROUND if loop == 'round_is_a_function' else ''
                    b = body
                    if twin == 'in_round':
                        if loop == 'other_task':
                            b = b.replace(AWAIT, 'println("{await t} {await o}")').replace('\n    js.push(o.take())', '')
                        elif loop == 'for_deeper':
                            b = b.replace('        ' + AWAIT + '\n', '').replace('    if true {\n        val t = ', '    val t = ').replace(
                                '        }\n    }\n    for q', '        }\n    for q').rstrip('}') + '    println("{await t}")\n}'
                        else:
                            b = b.replace(AWAIT, 'println("{await t}")')
                    b = ('' if not before else before + '\n') + 'var js: [Task[Int]] = []\n' + b
                    b += '\nfor t in js { println("{await t}") }'
                    sent = 'cur' if twin != 'own' else 'shared Acc(1)'
                    names = left if loop == 'round_is_a_function' else left.replace('(ch)', '(c)')
                    does = other.replace('go(c)', 'later(c, i)')
                    does = does.replace('(c,', '(ch,') if loop == 'round_is_a_function' else does
                    text = program(d, b, names, does, sent)
                    text = text.replace('MAKE', inside)
                    text = '\n'.join(ln for ln in text.split('\n') if ln.strip()) + '\n'
                    race = conflict and not one and twin == 'race'
                    out[f'loop.{loop}.{make}.{use}.{twin}'] = (text, race)
    for name, (decls, body, race) in MORE.items():
        out[name] = (program(decls, body, 'go(ch)', '', 'cur'), race)
    return out


# Outside the tables: (declarations, the body of main after SEND, a race?). RET_PLAIN
# hands the handle of its task back.
RET_PLAIN = f'func bg({CH}) -> Task[Int] {{\n    val w = spawn("w") {{ return go(ch) }}\n    return w.take()\n}}\n'
RET_PEEK = 'func bp() -> Task[Int] {\n    val w = spawn("p") { return peek() }\n    return w.take()\n}\n'
LATE = 'val t = spawn("t") {\n    val k = m.lock()\n    return peek()\n}\n'
UNDER = 'if true {\n    val k = m.lock()\n    BODY\n}\nprintln("{await t}")'
MORE = {
    # The callee waits by the end of a handle that another function gave it.
    'callee_waits_by_the_end': (RET_PLAIN + f'func all({CH}) {{\n    val w = bg(ch)\n    println("up")\n}}\n', NEW + '\n' + LATE + UNDER.replace('BODY', 'all(c)'), False),
    'callee_waits_or_returns': (RET_PLAIN + f'func all({CH}, now: Bool) {{\n    var w = bg(ch)\n    if now {{ return }}\n    println("{{await w}}")\n}}\n', NEW + '\n' + LATE + UNDER.replace('BODY', 'all(c, true)'), False),
    'callee_keeps_the_handle': (RET_PLAIN + f'func all({CH}, var ws: [Task[Int]]) {{\n    val w = bg(ch)\n    ws.push(w.take())\n}}\n',
                                NEW + '\nvar ws: [Task[Int]] = []\n' + LATE + UNDER.replace('BODY', 'all(c, ws)') + '\nfor w in ws { println("{await w}") }', True),
    # A guard of `read()` orders a task that only reads, and none that writes.
    'read_guard_of_a_reader': (RET_PEEK, 'val m = shared RWLock(0)\nval t = spawn("t") {\n    val k = m.write()\n    return go(c)\n}\nif true {\n    val k = m.read()\n    val w = bp()\n    println("{await w}")\n}\nprintln("{await t}")', False),
    'two_read_guards': (RET_PLAIN, 'val m = shared RWLock(0)\nval t = spawn("t") {\n    val k = m.read()\n    return peek()\n}\nif true {\n    val k = m.read()\n    val w = bg(c)\n    println("{await w}")\n}\nprintln("{await t}")', True),
    'awaited_on_one_way': (RET_PLAIN, NEW + '\nvar ws: [Task[Int]] = []\n' + LATE + UNDER.replace('BODY', 'val w = bg(c)\n    if k.get() > 3 { println("{await w}") } else { ws.push(w.take()) }') + '\nfor w in ws { println("{await w}") }', True),
    'handle_made_before_the_guard': (RET_PLAIN, NEW + '\n' + LATE + 'if true {\n    var w = spawn("n") { return 0 }\n    val k = m.lock()\n    w = bg(c)\n}\nprintln("{await t}")', True),
    'deferred_start': (f'func bg({CH}) {{\n    spawn("w") {{ println("{{go(ch)}}") }}\n}}\n', NEW + '\n' + LATE + UNDER.replace('BODY', 'defer bg(c)\n    println("x")'), True),
    'inner_guard_ends_first': (RET_PLAIN, NEW + '\nval m2 = shared Mutex(0)\n' + LATE + UNDER.replace('BODY', 'if true {\n        val k2 = m2.lock()\n        val w = bg(c)\n        println("{await w}")\n    }'), False),
    'lock_global': ('val GL = Mutex(0)\n' + f'func bg({CH}) {{\n    spawn("w") {{ println("{{go(ch)}}") }}\n}}\n', (LATE + UNDER.replace('BODY', 'bg(c)')).replace('m.lock', 'GL.lock'), True),
    # What the callee does itself is done under the lock; its task has nothing of it.
    'own_use_and_another_task': ('func bg(n: shared Channel[Int]) {\n    spawn("w") { println("{n.recv()}") }\n    println("{peek()}")\n}\n', NEW + '\nval n = shared Channel[Int](2)\nn.send(1)\nval t = spawn("t") {\n    val k = m.lock()\n    return go(c)\n}\n' + UNDER.replace('BODY', 'bg(n)'), False),
}


# Refused though correct: patterns, each with its reason.
OVER = (
    # `c.send(cur)`, then a call by name that takes from `c`: an object of that type was sent before.
    *(f'start.{way}.code_after.*.over' for way in ('callee', 'deeper', 'method', 'handle_ends', 'handle_dropped')),
    *(f'start.{way}.task_before.takes_writes.over' for way in ('callee', 'deeper', 'method')),
    *(f'loop.{loop}.{make}' for loop in ('for', 'for_deeper', 'while')
      for make in ('*.global_reads.in_round', 'before.global_reads.race', 'global.global_reads.race')),
    # A task written under the guard and awaited there: its own code takes no lock.
    *(f'start.{way}.{place}.*.over' for way in ('lambda', 'in_place')
      for place in ('task_before', 'callee_task_before', 'left_by_a_task', 'under_a_lambda', 'turns')),
    # A turn that a handle's end makes wait.
    'start.handle_*.turns.*.over',
    # `await ws[0]` is not followed to the task in the list (nor is it with no lock).
    'start.handed_back.*.over', 'start.in_a_list.*.over',
    # The lock of a field (`val l = self.l`) is not known to be the caller's `m`.
    'start.service.*.takes_it',
    # A lock global that a function takes is not in what its caller knows of the task it hands back.
    *(f'loop.round_is_a_function.global.{use}.race' for use in ('takes_writes', 'takes_reads', 'global_reads')),
)
# Accepted though it races: two runs of one `spawn`, with a lock or without (#4048).
KNOWN = ('loop.task_of_the_next.*.race',)


def slowly(text):
    """The same program with a sleep in each round of its loops: the optimizer
    makes one access of a loop that calls nothing, and that seldom meets the other
    side's. (For --tsan alone, which is run by hand: no test waits for it.)"""
    text = re.sub(r'for i in range\((\d{4,})\) \{ (.*) \}', r'for i in range(12) {\n        \2\n        Time.sleep(1)\n    }', text)
    return 'import time\n' + text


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
        where = args.keep or tmp
        os.makedirs(where, exist_ok=True)

        def check(item):
            name, (text, races) = item
            path = os.path.join(where, ('bad_' if races else 'ok_') + name.replace('.', '-') + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            if args.tsan:
                checks[0] += 1
                said = tsan(ironc, path, races)
                return [f'{name} (run): {said}'] if said else []
            wrong = []
            must = races and not any(fnmatch.fnmatch(name, p) for p in KNOWN if '.before.' not in name and '.global.' not in name) or any(fnmatch.fnmatch(name, p) for p in OVER)
            for mode in args.modes.split(','):
                checks[0] += 1
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True,
                                   timeout=120)
                said = r.stdout + r.stderr
                if not (('error[E0379]' in said or 'error[E0380]' in said) if must else r.returncode == 0):
                    wrong.append(f'{name} ({mode}): expected {"E0379" if must else "accepted"}, '
                                 f'exit {r.returncode}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as spare:
            bad = [w for ws in spare.map(check, todo.items()) for w in ws]
    for w in bad:
        print(w)
    print(f'{len(todo)} programs, {checks[0]} checks, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
