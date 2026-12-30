#!/usr/bin/env python3
"""What a named function given to a method of a list does with the elements
(#3897).

`xs.forEach(f)`, `map`, `filter` and `reduce` give `f` every element, so the
call uses what the elements reach as `for x in xs { f(x) }` does. Every program
is a list of elements that lead to an `Acc` (SHAPES), a place that holds the
list (PLACES), a method and a way to name the function (STAGES), and what runs
at the same time (BESIDE). `f` writes the object or only reads it, and the
object is the one the other side uses or one of its own.

Where the two may be one object and one side writes, the program must be E0379
(or E0380 in the other direction). Every other program must be accepted, unless
the same program with the loop is refused too: that is a limit of the rule for
handles and not of the method. Such programs are counted, never more than
SAME_AS_LOOP.

Usage: list_function_matrix.py IRONC [-j N] [--part K/N] [--modes M,..] [--keep DIR] [CELL...]
       CELL is SHAPE.PLACE.STAGE.DOES.ORIGIN.BESIDE, any part may be `*`, or
       the name of one of MORE.
"""
import argparse
import fnmatch
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
object Part {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
}
var cur = shared Acc(1)
func peek() -> Int { return cur.v }
func bump() { cur.v += 1 }
func add(a: shared Acc) { cur = a }
func up(a: shared Acc) { for i in range(200000) { a.v += 1 } }
func look(a: shared Acc) {
    var s = 0
    for i in range(200000) { s += a.v }
    if s == 7 { println("seven") }
}
'''
# name: (type of an element, one that leads to `X`, what `up` is given from `e`)
SHAPES = {
    'handle': ('shared Acc', 'X', 'DO(e)'),
    'optional': ('shared Acc?', 'X', 'if e != null { DO(e) }'),
    'weak': ('weak Acc', 'X.weak()', 'val h = e.shared()\n    if h != null { DO(h) }'),
    'object': ('Part', 'Part(X)', 'DO(e.a)'),
    'behind': ('shared Part', 'shared Part(X)', 'DO(e.a)'),
    'list': ('[shared Acc]', '[X]', 'for a in e { DO(a) }'),
    'list_stage': ('[shared Acc]', '[X]', 'e.forEach(DO)'),
}
# name: (declarations, statements before the task, the list)
PLACES = {
    'local': ('', 'val xs: [T] = [X]', 'xs'),
    'shared': ('', 'val xs: shared [T] = shared [X]', 'xs'),
    'field': ('object Bag {\n    val l: [T]\n    init(l: [T]) { self.l = l.copy() }\n}\n',
              'val b = shared Bag([X])', 'b.l'),
    'literal': ('', '', '[X]'),
    'stage': ('func every(e: T) -> Bool { return true }\n', 'val xs: [T] = [X]', 'xs.filter(every)'),
}
# name: (declaration of `f` and what names it, the statement, the loop)
WORK = 'func work(e: T) -> R {\n    BODY\n    RESULT\n}\n'
STAGES = {
    'forEach': ('Void', '', 'L.forEach(work)'),
    'map': ('Int', 'return 1', 'val r = L.map(work)'),
    'filter': ('Bool', 'return true', 'val r = L.filter(work)'),
    'reduce': ('Int', 'return s', 'val r = L.reduce(0, work)'),
    'sum': ('Int', 'return 1', 'val r = L.map(work).sum()'),
    'local_val': ('Void', '', 'val f = work\nL.forEach(f)'),
    'callee': ('Void', '', 'go(L)'),
}
FUNCTIONS = {
    'callee': 'func go(l: [T]) { l.forEach(work) }\n',
}
MAIN = '''func main() {
    var sum = 0
    val o = shared Acc(1)
    ORIGIN
    BEFORE
    BODY
    println("{sum} {o.v}")
}
'''
TASK = 'val t = spawn("t") {\n        RUN\n        return 1\n    }\n    '
# name: (the body, does it write). A task that calls a function which names
# `cur` is E0380 whatever else it does, so the other direction is in MORE.
BESIDE = {
    'reads': (TASK + 'for i in range(200000) { sum += peek() }\n    sum += await t', False),
    'writes': (TASK + 'for i in range(200000) { bump() }\n    sum += await t', True),
}


def more_of(task, before='add(o)\n    val xs = [o]', head='', beside='sum += peek()'):
    return (HEAD + head + 'func main() {\n    var sum = 0\n    val o = shared Acc(1)\n    ' + before +
            '\n    val t = spawn("t") {\n        ' + task.replace('\n', '\n        ') + '\n        return 1\n    }\n'
            '    for i in range(200000) { ' + beside + ' }\n    println("{await t} {sum} {o.v}")\n}\n')


PUBLISH = 'func publish(a: shared Acc) {\n    cur = a\n    up(a)\n}\n'
FIRST = 'func first(a: shared Acc) -> Bool {\n    cur = a\n    return true\n}\n'
PICK = 'func pick(b: shared Acc, a: shared Acc) -> shared Acc {\n    DO(b)\n    return a\n}\n'
MAPS = 'func mk(a: shared Acc) -> shared Acc {\n    up(a)\n    return %s\n}\n'
DROPS = '''object Drops {
    val l: [shared Acc]
    init(l: [shared Acc]) { self.l = l.copy() }
    drop { self.l.forEach(DO) }
}
'''
TURNS = HEAD + '''func main() {
    val o = shared Acc(1)
    val xs = [o]
    for i in range(8) parallel { xs.forEach(DO) }
    println("{o.v}")
}
'''
CAPTURED = HEAD + '''func main() {
    val o = shared Acc(1)
    val xs = [o]
    val t = spawn("t") {
        TASK
        return 1
    }
    BESIDE
    println("{await t}")
}
'''
# What the function does with the object is done by a block or a method that the
# code does not name. (`o` is captured, so no summary answers for it.)
def hidden_of(head, use, element='o', kind='shared Acc', beside='o.v += 1'):
    return (HEAD + head + 'func g(a: ' + kind + ') {\n    ' + use + '\n}\nfunc main() {\n    val o = shared Acc(1)\n'
            '    val xs = [' + element + ']\n    val t = spawn("t") {\n        xs.forEach(g)\n        return 1\n    }\n'
            '    for i in range(200000) { ' + beside + ' }\n    println("{await t} {o.v}")\n}\n')


BLOCK = 'object Has {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    %s\n}\n'
READS = '{ if self.a.v == -1 { println("x") } }'
KEY = '''object Key impl Hashable {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    pure func hash() -> Int { return self.a.v }
    pure func equals(other: Hashable) -> Bool { return false }
}
'''
LOCK = 'shared Mutex[shared Acc]'
# Outside the table: (the program, is it a race?)
MORE = {
    # The object is new and the function is what gives it to the global.
    'published': (more_of('xs.forEach(publish)', 'val xs = [o]', PUBLISH), True),
    'published_by_name': (more_of('val f = publish\nxs.forEach(f)', 'val xs = [o]', PUBLISH), True),
    'published_literal': (more_of('[shared Acc(2)].forEach(publish)', head=PUBLISH), True),
    'published_first': (more_of('xs.filter(first).forEach(up)', 'val xs = [o]', FIRST), True),
    'published_after': (more_of('xs.forEach(up)\nxs.forEach(add)', 'val xs = [o]'), True),
    # A list with no name.
    'unnamed_new': (more_of('[shared Acc(2), shared Acc(3)].forEach(up)'), False),
    'unnamed_mixed': (more_of('[shared Acc(2), o].forEach(up)'), True),
    'unnamed_made': (more_of('make().forEach(up)', head='func make() -> [shared Acc] { return [shared Acc(4)] }\n'), False),
    'unnamed_global': (more_of('make().forEach(up)', head='func make() -> [shared Acc] { return [cur] }\n'), True),
    # `map` hands out what the function returned.
    'map_new': (more_of('val r = xs.map(mk)\nup(r[0])', 'add(o)\n    val xs = [shared Acc(2)]', MAPS % 'shared Acc(a.v)'), False),
    'map_same': (more_of('val r = xs.map(mk)\nup(r[0])', 'add(o)\n    val xs = [shared Acc(2)]', MAPS % 'a'), False),
    'map_unnamed': (more_of('val r = [shared Acc(2)].map(mk)\nup(r[0])', head=MAPS % 'a'), False),
    'map_global': (more_of('val r = xs.map(mk)\nup(r[0])', 'add(o)\n    val xs = [shared Acc(2)]',
                           MAPS.replace('    up(a)\n', '') % 'cur'), True),
    'map_shared': (more_of('val r = xs.map(mk)\nup(r[0])', head=MAPS.replace('    up(a)\n', '') % 'a'), True),
    'map_published': (more_of('val r = xs.map(mk)\nr.forEach(publish)', 'val xs = [shared Acc(2)]', MAPS % 'a' + PUBLISH), True),
    # `reduce` gives the function what it returned for the element before.
    'reduce_back': (more_of('val r = xs.reduce(shared Acc(9), pick)', 'add(o)\n    val xs = [o, o]', head=PICK.replace('DO', 'up')), True),
    'reduce_back_read': (more_of('val r = xs.reduce(shared Acc(9), pick)', 'add(o)\n    val xs = [o, o]', head=PICK.replace('DO', 'look')), False),
    # Which function it is depends on the run.
    'function_var': (more_of('var f = look\nf = up\nxs.forEach(f)'), True),
    'function_field': (more_of('xs.forEach(h.f)', 'add(o)\n    val h = Has(up)\n    val xs = [o]',
                               'object Has { val f: func(shared Acc) -> Void }\n'), True),
    'function_element': (more_of('xs.forEach(all[1])', head='val all = [look, up]\n'), True),
    # It is given the object and does nothing with it.
    'idle': (more_of('xs.forEach(idle)', head='func idle(a: shared Acc) {}\n', beside='bump()'), False),
    'idle_filter': (more_of('val r = xs.filter(idle)\nsum_of(r)', head='func idle(a: shared Acc) -> Bool { return true }\n'
                            'func sum_of(l: [shared Acc]) { for a in l { up(a) } }\n'), True),
    'text': (more_of('xs.forEach(say)', head='func say(a: shared Acc) { println("{a.v}") }\n', beside='bump()'), True),
    'drop_in_function': (hidden_of(BLOCK % ('drop ' + READS), 'val z = Has(a)'), True),
    'drop_in_channel': (hidden_of(BLOCK % 'drop { self.a.v += 1 }', 'val c = Channel[Has](1)\n    c.send(Has(a))'), True),
    'drop_in_lock': (hidden_of(BLOCK % 'drop { self.a.v += 1 }',
                               'val m = Mutex[Has](Has(shared Acc(2)))\n    m.lock().set(Has(a))'), True),
    'copy_in_function': (hidden_of(BLOCK % ('copy ' + READS), 'val z = a.copy()', 'Has(o)', 'Has'), True),
    'hash_in_function': (hidden_of(KEY, 'var s = Set[Key]()\n    s.add(Key(a))'), True),
    'lock_only': (hidden_of('', 'val k = a.lock()', 'shared Mutex[shared Acc](o)', LOCK), False),
    'lock_replaced': (hidden_of('', 'a.lock().set(shared Acc(2))', 'shared Mutex[shared Acc](shared Acc(4))', LOCK,
                                'val k = xs[0].lock()\n        k.get().v += 1'), False),
    'lock_beside': (hidden_of('', 'a.lock().get().v += 1', 'shared Mutex[shared Acc](o)', LOCK), True),
    # A lambda is read where it is written.
    'lambda': (more_of('xs.forEach(func(a: shared Acc) { up(a) })'), True),
    'lambda_read': (more_of('xs.forEach(func(a: shared Acc) { look(a) })'), False),
    # A task the function starts.
    'starts_task': (more_of('xs.forEach(start)', head='func start(a: shared Acc) {\n    val t = spawn("x") {\n        up(a)\n'
                            '        return 1\n    }\n    val r = await t\n}\n'), True),
    # Code the compiler runs.
    'drop': (more_of('val d = Drops(xs.copy())', head=DROPS.replace('DO', 'up')), True),
    'drop_read': (more_of('val d = Drops(xs.copy())', head=DROPS.replace('DO', 'look')), False),
    # The turns of a parallel `for`, which is checked in every mode.
    'turns': (TURNS.replace('DO', 'up'), 'always'),
    'turns_read': (TURNS.replace('DO', 'look'), False),
    # No global: the task and the code beside it hold the list or the object.
    'captured': (CAPTURED.replace('TASK', 'up(o)').replace('BESIDE', 'xs.forEach(up)'), True),
    'captured_list': (CAPTURED.replace('TASK', 'xs.forEach(up)').replace('BESIDE', 'for i in range(200000) { o.v += 1 }'), True),
    'captured_read': (CAPTURED.replace('TASK', 'xs.forEach(look)').replace('BESIDE', 'println("{o.v}")'), False),
    'captured_read_write': (CAPTURED.replace('TASK', 'xs.forEach(look)').replace('BESIDE', 'for i in range(200000) { o.v += 1 }'), True),
}

# (`[Part(o)]` in the task: it captures `o` and puts it in an object.)
SAME_AS_LOOP = 4


def hash_of(name):
    return sum(name.encode())


def loop_of(stage, text):
    """The program with a loop where the method is."""
    if stage == 'callee':
        return text.replace('l.forEach(work)', 'for x in l { work(x) }')
    call = 'val q = work(0, x)' if stage == 'reduce' else 'val q = work(x)' if stage in ('map', 'filter', 'sum') \
        else 'f(x)' if stage == 'local_val' else 'work(x)'
    old = STAGES[stage][2].split('\n')[-1]
    at = re.escape(old).replace('L', '(.+)', 1)
    out = re.sub(r'(?m)^( *)' + at + '$', lambda m: '%sfor x in %s { %s }' % (m.group(1), m.group(2), call), text)
    return out


def program(shape, place, stage, does, origin, beside):
    kind, value, use = SHAPES[shape]
    decls, before, where = PLACES[place]
    result, back, run = STAGES[stage]
    body, writes = BESIDE[beside]
    use = use.replace('DO', 'up' if does == 'write' else 'look')
    work = WORK.replace('BODY', use).replace('RESULT', back)
    if stage == 'reduce':
        work = work.replace('(e: T)', '(s: Int, e: T)')
    of = 'o' if origin == 'same' else 'shared Acc(2)'
    if shape == 'weak' and origin == 'own':
        before = 'val own = shared Acc(2)\n    ' + before
        of = 'own'
    text = HEAD + decls + work.replace('R {', result + ' {') + FUNCTIONS.get(stage, '') + MAIN
    text = text.replace('ORIGIN', 'add(o)' if origin == 'same' else '').replace('BEFORE', before)
    text = text.replace('    BODY', '    ' + body).replace('RUN', run.replace('L', where).replace('\n', '\n        '))
    text = text.replace('X', value.replace('X', of)).replace('T)', kind + ')').replace('[T]', '[' + kind + ']')
    race = origin == 'same' and (does == 'write' or writes)
    return text, race


def cells():
    out = {}
    # Every shape and every place with every stage would say little more than
    # each of them with one of the others.
    for shape in SHAPES:
        for place in PLACES:
            for stage in STAGES:
                # (A parameter of another type; a list of another type.)
                if (stage, place) == ('callee', 'shared') or (shape, place) == ('optional', 'literal') \
                        or (stage, place) == ('local_val', 'literal'):   # (`work\n[x]` is an index)
                    continue
                if sum((shape != 'handle', place != 'local', stage != 'forEach')) > 2:
                    continue
                for does in ('write', 'read'):
                    for origin in ('same', 'own'):
                        for beside in BESIDE:
                            name = '.'.join((shape, place, stage, does, origin, beside))
                            text, race = program(shape, place, stage, does, origin, beside)
                            out[name] = (text, race, loop_of(stage, text))
    for name, (text, race) in MORE.items():
        out[name] = (text, race, None)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--part', default='1/1')
    ap.add_argument('--modes', default='on,strict,off')
    ap.add_argument('--keep')
    ap.add_argument('cells', nargs='*')
    args = ap.parse_intermixed_args()
    todo = {n: c for n, c in cells().items() if not args.cells or any(fnmatch.fnmatch(n, p) for p in args.cells)}
    part, parts = (int(x) for x in args.part.split('/'))
    todo = dict(list(todo.items())[part - 1::parts])
    modes = args.modes.split(',')
    with tempfile.TemporaryDirectory() as tmp:
        where = args.keep or tmp
        os.makedirs(where, exist_ok=True)

        def says(name, text, mode):
            path = os.path.join(where, name + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            r = subprocess.run([args.ironc, 'check', '--borrow-check=' + mode, path], capture_output=True, text=True,
                               timeout=120)
            said = r.stdout + r.stderr
            codes = set(re.findall(r'error\[(E\d+)\]', said))
            if codes - {'E0379', 'E0380'} or (r.returncode != 0) != bool(codes):
                return 'broken', said
            return ('refused' if codes else 'accepted'), said

        def check(item):
            name, (text, race, loop) = item
            wrong, same = [], 0
            for n, mode in enumerate(modes):
                # (One program in eight shows that the rule is what refuses.)
                if mode == 'off' and loop and hash_of(name) % 8:
                    continue
                want = 'refused' if race == 'always' or (race and mode != 'off') else 'accepted'
                file = ('bad_' if race else 'ok_') + name.replace('.', '-')
                got, said = says(file, text, mode)
                if got == want:
                    continue
                if got == 'refused' and loop and says('loop_' + name.replace('.', '-'), loop, mode)[0] == 'refused':
                    same += 1
                    if args.keep:
                        print('as the loop:', name, mode)
                    continue
                wrong.append(f'{name} ({mode}): expected {want}, got {got}\n{said[:600]}')
            return wrong, same

        with ThreadPoolExecutor(args.j) as pool:
            done = list(pool.map(check, todo.items()))
    bad = [w for ws, _ in done for w in ws]
    same = sum(s for _, s in done)
    for w in bad[:100]:
        print(w)
    print(f'{len(todo)} programs, {len(bad)} wrong, {same} correct ones refused as the loop is')
    if same > SAME_AS_LOOP:
        print(f'more than {SAME_AS_LOOP} correct programs are refused')
    return 1 if bad or not todo or same > SAME_AS_LOOP else 0


if __name__ == '__main__':
    sys.exit(main())
