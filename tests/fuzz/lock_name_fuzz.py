#!/usr/bin/env python3
"""Random functions that put objects in locks and use them by name (#3866).

    lock_name_fuzz.py run IRONC FIRST COUNT [-jN] [--mode on|strict] [--keep DIR] [--tsan] [--ways]
    lock_name_fuzz.py show SEED [--ways]

Each program has two threads. One calls a generated function that makes
objects, puts them in locks (itself, through a callee, in a wrapper), takes a
guard or not, and uses them by the names it has for them. The other thread uses
what is in the locks, or calls the function too.

`races` runs the function twice, with the real objects and the real contents of
each lock. An object the function made is known to the other thread only
through a lock, so an access is a race exactly when the object is in a lock at
that moment, this thread does not hold that lock, the other thread uses what is
in it, and one of the two writes. An object that was taken out of the lock
again under it is ordered: who used it had the lock before.

An accepted program with a race fails the run. A refused program without one
is counted, and fails the run unless what it does is in `KNOWN`: there the rule
says that it does not follow the program that far. `--ways` writes the same
functions with two more ways to an object (#3890): a channel of the function
it is sent on and received from, and a lock of the function that has it too.
The queue and that lock are run with their real contents. `--tsan` builds each
program without the check and compares `races` with ThreadSanitizer.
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
object Nd {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
}
object Bx {
    val m: Mutex[shared Cell]
}
object Bn {
    val m: Mutex[shared Nd]
}
val G = Mutex(shared Cell(0))
func mk() -> shared Cell { return shared Cell(0) }
func id(c: shared Cell) -> shared Cell { return c }
func bump(c: shared Cell) {
    val own = Mutex(0)
    for i in range(300) {
        own.lock().set(i)
        c.v += 1
    }
}
func rd(c: shared Cell) -> Int {
    val own = Mutex(0)
    var s = 0
    for i in range(300) {
        own.lock().set(i)
        s += c.v
    }
    return s
}
func deep(c: shared Cell) { bump(c) }
func store(b: shared Bx, c: shared Cell) { b.m.lock().set(c) }
func link(b: shared Bn, c: shared Cell) { b.m.lock().set(shared Nd(c)) }
func storeg(c: shared Cell) { G.lock().set(c) }
func see(b: shared Bx) { for i in range(100) { b.m.lock().get().v += 1 } }
func look(b: shared Bx) {
    var s = 0
    for i in range(100) { s += b.m.lock().get().v }
    println("{s >= 0}")
}
func seen(b: shared Bn) { for i in range(100) { b.m.lock().get().c.v += 1 } }
func lookn(b: shared Bn) {
    var s = 0
    for i in range(100) { s += b.m.lock().get().c.v }
    println("{s >= 0}")
}
func seeg() { for i in range(100) { G.lock().get().v += 1 } }
'''
# b, o: locks of a cell; n: a lock of an object that has one; G: a global.
LOCKS = {'b': 'b.m', 'o': 'o.m', 'n': 'n.m', 'G': 'G'}
OTHER = {'b': [('see(b)', True), ('look(b)', False)], 'o': [('see(o)', True), ('look(o)', False)],
         'n': [('seen(n)', True), ('lookn(n)', False)], 'G': [('seeg()', True)]}
# What a program does that the rule refuses though it is correct.
KNOWN = {
    'replaced': 'the object was taken out of the lock again before the use',
    'given': 'the caller hands the object to the function by a name of its own',
    'joined': 'the name was given an object that is in a lock at another time, or stands in a list with one',
    'reads': 'both threads only read: a use under a lock counts as a write',
    'mixed': 'the channel or the lock of the function had an object that is in a lock, and gives another one here',
    'takes': 'both threads call the function, and what it takes out of its own channel or lock counts as taken out of the other',
    'value': 'both threads call one function value, which is not known to leave what is in the lock alone',
}


class Gen:
    """A function as a list of statements. The names are numbered; what each
    one holds is found by `Run`."""

    def __init__(self, seed, ways=False):
        self.r = random.Random(seed)
        self.seed, self.channel, self.private = seed, False, None
        self.n = 0
        self.tags = set()
        r = self.r
        self.given = r.random() < 0.15
        names = ['p'] if self.given else []
        # With one lock no other part of the rule has a reason to refuse.
        self.locks = r.sample(sorted(LOCKS), r.choice((1, 1, 1, 1, 2, 3)))
        self.body = self.block(names, set(), r.randint(3, 8), 0)
        self.gives = r.choice(names) if names and r.random() < 0.3 else None
        self.form = r.choice(('func', 'func', 'func', 'outer', 'lambda', 'method', 'fnval'))
        if self.gives or self.given:
            self.form = 'func'
        self.after = r.random() < 0.8
        self.twice = r.random() < 0.15
        self.other = [r.choice(OTHER[k]) + (k,) for k in self.locks if r.random() < 0.7] or [OTHER[self.locks[0]][0] + (self.locks[0],)]
        if r.random() < 0.15:
            k = r.choice(sorted(LOCKS))
            self.other.append(r.choice(OTHER[k]) + (k,))
        if ways:
            self.weave()

    def name(self):
        self.n += 1
        return f'x{self.n}'

    def block(self, names, held, count, depth):
        out, mine = [], names
        for _ in range(count):
            out += self.stmt(mine, held, depth)
        return out

    def stmt(self, names, held, depth):
        r = self.r
        cells = [x for x in names if x[0] in 'xp']
        if not cells or r.random() < 0.18:
            x = self.name()
            names.append(x)
            return [('new', x, r.choice(('shared Cell(0)', 'mk()', 'id(mk())')))]
        x = r.choice(cells)
        kind = r.choices(('store', 'use', 'alias', 'wrap', 'under', 'via', 'loop', 'if', 'again', 'list', 'defer'),
                         (26, 26, 8, 6, 10, 6, 6, 5, 6, 5, 2))[0]
        if kind == 'store':
            k = r.choice(self.locks)
            if k in held:
                return [('use', x, 'bump(%s)', True)]
            if k == 'n':
                return [('storen', x, r.choice(('new', 'field', 'call')))]
            return [('store', x, k, r.choice(('set', 'call', 'guard', 'guard_use')))]
        if kind == 'use':
            return [('use', x) + r.choice((('bump(%s)', True), ('deep(%s)', True), ('%s.v += 1', True), ('println("{rd(%s)}")', False)))]
        if kind == 'alias':
            y = self.name()
            names.append(y)
            return [('alias', y, x, r.choice(('%s', 'id(%s)')))]
        if kind == 'wrap':
            y = self.name()
            names.append(y)
            return [('wrap', y, x, r.choice(('Nd(%s)', 'shared Nd(%s)')))]
        if kind == 'list':
            y = self.name()
            z = r.choice(cells)
            at = r.randint(0, 1)
            names.append(y)
            return [('list', y, x, z, at)]
        if kind == 'under' and not held:
            k = r.choice(self.locks)
            return [('under', k, self.block(list(names), {k}, r.randint(1, 2), 9))]
        if kind == 'via' and not held:
            k = r.choice(self.locks)
            return [('via', k) + r.choice(OTHER[k])]
        if kind == 'loop' and depth < 1 and not held:
            return [('loop', self.block(list(names), held, r.randint(1, 3), depth + 1))]
        if kind == 'if' and depth < 2 and not held:
            return [('if', self.block(list(names), held, r.randint(1, 2), depth + 1))]
        if kind == 'again' and x != 'p':
            return [('again', x)]
        if kind == 'defer' and depth == 0 and not held:
            return [('defer', x)]
        return [('use', x, 'bump(%s)', True)]

    def weave(self):
        """Puts steps through a channel and through a lock of the function
        between the statements. (Another random stream: the function around
        them is the one the seed has without `--ways`.)"""
        r = random.Random(self.seed * 7919 + 13)
        self.channel = r.random() < 0.65
        self.private = None if self.channel and r.random() < 0.6 else r.choice(('mutex', 'object'))
        self.queued = 0

        def step(names, depth):
            cells = [x for x in names if x[0] in 'xp']
            kinds = (['send', 'recv', 'recv'] if self.channel else []) + (['lset', 'luse', 'luse'] if self.private else [])
            kind = r.choice(kinds)
            if kind == 'recv':
                y = self.name()
                names.append(y)
                # (Never one more than was sent, or the function waits for ever.)
                full = depth == 0 and self.queued > 0
                if full:
                    self.queued -= 1
                out = [('recv', y, full)]
                return out + ([('use', y, 'bump(%s)', True)] if r.random() < 0.6 else [])
            if kind == 'luse':
                return [('luse', r.choice(('direct', 'guard', 'field') if self.private == 'mutex' else ('call', 'field')))]
            if not cells:
                return []
            if kind == 'send' and depth == 0:
                self.queued += 1
            return [(kind, r.choice(cells)) + ((r.choice(('set', 'call')),) if kind == 'lset' else ())]

        def walk(b, names, depth):
            out, names = [], list(names)
            for s in b:
                if r.random() < 0.4:
                    out += step(names, depth)
                if s[0] in ('loop', 'if', 'under'):
                    s = s[:-1] + (walk(s[-1], names, depth + 1),)
                elif s[0] in ('new', 'alias', 'wrap', 'list'):
                    names.append(s[1])
                out.append(s)
            for _ in range(r.randint(1, 3)):
                out += step(names, depth)
            return out
        self.body = walk(self.body, ['p'] if self.given else [], 0)

    # The program as text.
    def text(self):
        again = set()

        def walk(b):
            for s in b:
                if s[0] == 'again':
                    again.add(s[1])
                for part in s:
                    if isinstance(part, list):
                        walk(part)
        walk(self.body)
        out = []

        def let(x):
            return 'var ' if x in again else 'val '

        def emit(b, pad):
            for s in b:
                k = s[0]
                if k == 'new':
                    line = [f'{let(s[1])}{s[1]} = {s[2]}']
                elif k == 'alias':
                    line = [f'{let(s[1])}{s[1]} = {s[3] % s[2]}']
                elif k == 'wrap':
                    line = [f'val w{s[1]} = {s[3] % s[2]}', f'{let(s[1])}{s[1]} = w{s[1]}.c']
                elif k == 'list':
                    line = [f'val l{s[1]} = [{s[2]}, {s[3]}]', f'{let(s[1])}{s[1]} = l{s[1]}[{s[4]}]']
                elif k == 'again':
                    line = [f'{s[1]} = shared Cell(1)']
                elif k == 'use':
                    line = [s[2] % s[1]]
                elif k == 'defer':
                    line = [f'defer bump({s[1]})']
                elif k == 'via':
                    line = [s[2]]
                elif k == 'send':
                    line = [f'ch.send({s[1]})']
                elif k == 'recv':
                    line = ([] if s[2] else ['ch.send(shared Cell(2))']) + [f'{let(s[1])}{s[1]}: shared Cell = ch.recv()']
                elif k == 'lset':
                    line = [f'store(l, {s[1]})' if s[2] == 'call' and self.private == 'object' else f'{mine_at}.lock().set({s[1]})']
                elif k == 'luse':
                    line = {'direct': [f'bump({mine_at}.lock().get())'], 'field': [f'for i in range(300) {{ {mine_at}.lock().get().v += 1 }}'],
                            'guard': ['if true {', f'    val g = {mine_at}.lock()', '    val x = g.get()', '    bump(x)', '}'],
                            'call': ['see(l)']}[s[1]]
                elif k == 'store':
                    m = LOCKS[s[2]]
                    line = {'set': [f'{m}.lock().set({s[1]})'],
                            'call': [f'storeg({s[1]})' if s[2] == 'G' else f'store({s[2]}, {s[1]})'],
                            'guard': ['if true {', f'    val g = {m}.lock()', f'    g.set({s[1]})', '}'],
                            'guard_use': ['if true {', f'    val g = {m}.lock()', f'    g.set({s[1]})', f'    bump({s[1]})', '}']}[s[3]]
                elif k == 'storen':
                    line = {'new': [f'n.m.lock().set(shared Nd({s[1]}))'], 'field': [f'n.m.lock().get().c = {s[1]}'],
                            'call': [f'link(n, {s[1]})']}[s[2]]
                else:
                    head = {'loop': 'for i in range(2) {', 'if': 'if q >= 0 {', 'under': 'if true {'}[k]
                    out.append(pad + head)
                    if k == 'under':
                        out.append(pad + f'    val g = {LOCKS[s[1]]}.lock()')
                    emit(s[-1], pad + '    ')
                    line = ['}']
                out.extend(pad + a for a in line)
        mine_at = 'l' if self.private == 'mutex' else 'l.m'
        if self.channel:
            out.append('    val ch = Channel[shared Cell](256)')
        if self.private:
            out.append('    val l = ' + ('Mutex(shared Cell(0))' if self.private == 'mutex' else 'shared Bx(Mutex(shared Cell(0)))'))
        emit(self.body, '    ')
        if self.gives:
            out.append(f'    return {self.gives}')
        body = '\n'.join(out) + '\n'
        # A lock that is only there is one more the caller cannot tell apart.
        mine = [k for k in ('b', 'o', 'n') if k in self.locks]
        typed = {'b': 'shared Bx', 'o': 'shared Bx', 'n': 'shared Bn'}
        given = ''.join(f'{k}, ' for k in mine)
        sig = ''.join(f'{k}: {typed[k]}, ' for k in mine) + 'q: Int' + (', p: shared Cell' if self.given else '')
        ret = ' -> shared Cell' if self.gives else ''
        decls, setup, call = f'func put({sig}){ret} {{\n{body}}}\n', '', f'put({given}1)'
        if self.form == 'outer':
            decls += f'func outer({sig}) {{ put({given}q) }}\n'
            call = f'outer({given}1)'
        elif self.form == 'method':
            inner = re.sub(r'\b([bon])\.m\b', r'self.\1.m', body)
            inner = re.sub(r'\b(store|link|see|look|seen|lookn)\(([bon])\b', r'\1(self.\2', inner)
            decls = ('object Sv {\n' + ''.join(f'    val {k}: {typed[k]}\n' for k in mine) + '    val w: Int\n    func put(q: Int) {\n'
                     + '\n'.join('    ' + a for a in inner.rstrip('\n').split('\n')) + '\n    }\n}\n')
            setup, call = f'    val sv = shared Sv({given}1)\n', 'sv.put(1)'
        elif self.form == 'lambda':
            decls = ''
            setup = '    val f = func(q: Int) {\n' + '\n'.join('    ' + a for a in body.rstrip('\n').split('\n')) + '\n    }\n'
            call = 'f(1)'
        elif self.form == 'fnval':
            setup, call = f'    val f: threadsafe func({''.join(typed[k] + ', ' for k in mine)}Int) -> Void = put\n', f'f({given}1)'
        used, lines = set(self.locks) | {o[2] for o in self.other}, []
        if self.given:
            lines.append('val p = shared Cell(0)')
            call = f'put({given}1, p)'
        if self.gives:
            lines.append(f'val y = {call}')
            if self.after:
                lines.append('bump(y)')
        else:
            lines.append(call)
        if self.given and self.after:
            lines.append('bump(p)')
        theirs = lines if self.twice else [o[0] for o in self.other]

        def loop(what, pad):
            return f'{pad}for r in range(30) {{\n' + ''.join(f'{pad}    {a}\n' for a in what) + f'{pad}}}\n'
        made = {'b': 'shared Bx(Mutex(shared Cell(0)))', 'o': 'shared Bx(Mutex(shared Cell(0)))', 'n': 'shared Bn(Mutex(shared Nd(shared Cell(0))))'}
        head = HEAD if 'G' in used else '\n'.join(a for a in HEAD.split('\n') if 'G' not in a)
        return (head + decls + 'func main() {\n' + ''.join(f'    val {k} = {made[k]}\n' for k in made if k in used) + setup + '    val t = spawn("t") {\n' + loop(lines, ' ' * 8)
                + '        return 1\n    }\n' + loop(theirs, '    ') + '    println("{await t}")\n}\n')

    def families(self):
        """The names joined by what they are given, in no order."""
        of = {'p': 'p'}

        def root(x):
            while of.setdefault(x, x) != x:
                x = of[x]
            return x

        def walk(b):
            for s in b:
                if s[0] in ('new', 'alias', 'wrap', 'list', 'recv'):
                    root(s[1])
                if s[0] in ('alias', 'wrap', 'list'):
                    of[root(s[2])] = root(s[1])
                if s[0] == 'list':
                    of[root(s[3])] = root(s[1])
                for part in s:
                    if isinstance(part, list):
                        walk(part)
        walk(self.body)
        return {x: root(x) for x in of}

    # The run.
    def run(self):
        """Every access as (the locks the object is in and that are not held,
        writes), and what the function does through each lock."""
        lock = {k: ('first', k) for k in LOCKS}
        serial, once, seen, via, tags = [0], set(), [], [], set()
        family = self.families()
        stored = set()              # the families of what is in a lock, or was

        # What was put in the channel and in the lock of the function, by name.
        queue, own, through = [], [None], {'ch': set(), 'l': set()}
        names = {}

        def mixed(ob, way):
            """Another object than one of those that are in a lock."""
            of = through[way] | (through['ch'] if way == 'l' and through['l'] & {family.get(x) for x in names} else set())
            if of & stored and ob not in [v for v in lock.values()]:
                tags.add('mixed')

        def new():
            serial[0] += 1
            return serial[0]

        def access(ob, w, held, name=None):
            if family.get(name) in stored and not held:
                tags.add('joined')
            if name in names or (through['ch'] and family.get(name) in through['ch'] | {family.get(x) for x in names}):
                mixed(ob, 'ch')
            inside = frozenset(k for k, v in lock.items() if v == ob and k not in held)
            if inside:
                seen.append((inside, w))
            elif ob in once and not any(v == ob for v in lock.values()):
                tags.add('replaced')

        def put(k, ob, name):
            stored.add(family[name])
            lock[k] = ob
            once.add(ob)

        def go(b, env, held, late):
            for s in b:
                k = s[0]
                if k in ('new', 'again'):
                    env[s[1]] = new()
                elif k in ('alias', 'wrap'):
                    if k == 'wrap' and 'n' in self.locks and family[s[2]] in stored:
                        tags.add('joined')   # another wrapper of one cell, of the type the lock has
                    env[s[1]] = env[s[2]]
                elif k == 'list':
                    env[s[1]] = env[s[2 + s[4]]]
                elif k == 'use':
                    access(env[s[1]], s[3], held, s[1])
                elif k == 'defer':
                    late.append((env[s[1]], s[1]))
                elif k == 'send':
                    queue.append(env[s[1]])
                    through['ch'].add(family[s[1]])
                elif k == 'recv':
                    if not s[2]:
                        queue.append(new())
                    env[s[1]] = queue.pop(0)
                    names[s[1]] = True
                elif k == 'lset':
                    own[0] = env[s[1]]
                    through['l'].add(family[s[1]])
                elif k == 'luse':
                    mixed(own[0], 'l')
                    access(own[0], True, held)
                elif k == 'store':
                    put(s[2], env[s[1]], s[1])
                    if s[3] == 'guard_use':
                        access(env[s[1]], True, held | {s[2]})
                elif k == 'storen':
                    put('n', env[s[1]], s[1])
                elif k == 'via':
                    access(lock[s[1]], s[3], held | {s[1]})
                    via.append((s[1], s[3]))
                elif k == 'under':
                    go(s[2], env, held | {s[1]}, late)
                elif k == 'loop':
                    go(s[1], env, held, late)
                    go(s[1], env, held, late)
                elif k == 'if':
                    go(s[1], env, held, late)
        for _ in range(2):
            env, late = ({'p': new()} if self.given else {}), []
            queue.clear()
            own[0] = new()
            go(self.body, env, frozenset(), late)
            for ob, name in reversed(late):
                access(ob, True, frozenset(), name)
            if self.gives and self.after:
                access(env[self.gives], True, frozenset(), self.gives)
            if self.given and self.after:
                access(env['p'], True, frozenset(), 'p')
        return seen, via, tags | ({'given'} if self.given else set())

    def races(self):
        seen, via, tags = self.run()
        theirs = via if self.twice else [(k, w) for _, w, k in self.other]
        if self.twice and self.form in ('lambda', 'fnval'):
            tags.add('value')
        if self.twice and (self.channel or self.private):
            tags.add('takes')
        if any(k in inside for inside, _ in seen for k, _ in theirs):
            tags.add('reads')
        return any(k in inside and (w or mine) for inside, mine in seen for k, w in theirs), tags


def check(ironc, path, mode):
    r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True, timeout=120)
    text = r.stdout + r.stderr
    return r.returncode, sorted(set(re.findall(r'^error\[(E\d+)\]', text, re.M))), 'kept beside the lock' in text


def sanitized(ironc, path, racy):
    exe = path[:-5] + '.bin'
    r = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True, timeout=300,
                       cwd=os.path.dirname(path), env=dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O1'))
    if r.returncode:
        return None
    seen = False
    for _ in range(10 if racy else 2):
        t = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        seen = seen or 'data race' in t.stdout + t.stderr
        if seen:
            break
    os.remove(exe)
    return seen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('what', choices=('run', 'show'))
    ap.add_argument('rest', nargs='+')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--mode', default='on')
    ap.add_argument('--keep')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--ways', action='store_true')
    a = ap.parse_args()
    if a.what == 'show':
        g = Gen(int(a.rest[0]), a.ways)
        print(g.text())
        print('--', g.races())
        return 0
    ironc, first, count = os.path.abspath(a.rest[0]), int(a.rest[1]), int(a.rest[2])
    with tempfile.TemporaryDirectory(prefix='lock_name_') as tmp:
        work = os.path.abspath(a.keep) if a.keep else tmp
        os.makedirs(work, exist_ok=True)

        def one(seed):
            g = Gen(seed, a.ways)
            racy, tags = g.races()
            path = os.path.join(work, f's{seed}.iron')
            with open(path, 'w') as f:
                f.write(g.text())
            if a.tsan:
                saw = sanitized(ironc, path, racy)
                if saw is None:
                    return seed, 'not built', ''
                return seed, ('same' if saw == racy else 'a race the model does not have' if saw else 'a race not seen'), ''
            rc, codes, own = check(ironc, path, a.mode)
            if rc and (not codes or set(codes) - {'E0379', 'E0380'}):
                return seed, 'broken', ','.join(codes) or f'exit {rc}'
            why = ','.join(sorted(tags & set(KNOWN)))
            if racy:
                return seed, 'refused' if rc else 'RACE ACCEPTED', ''
            return seed, ('accepted' if not rc else 'refused by another part of the rule' if not own else
                          'refused, known' if why else 'REFUSED THOUGH CORRECT'), why
        with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
            answers = list(pool.map(one, range(first, first + count)))
    counts = {}
    for seed, what, why in answers:
        counts[what] = counts.get(what, 0) + 1
        if what in ('RACE ACCEPTED', 'REFUSED THOUGH CORRECT', 'broken', 'not built') or what.startswith('a race'):
            print(f'seed {seed}: {what} {why}')
    bad = sum(n for what, n in counts.items() if what not in ('refused', 'accepted', 'refused, known', 'refused by another part of the rule', 'same', 'a race not seen'))
    print(f'lock_name_fuzz{"" if bad else " OK"}: ' + ', '.join(f'{n} {what}' for what, n in sorted(counts.items())))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
