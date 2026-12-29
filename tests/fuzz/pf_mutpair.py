"""Mutation pairs whose required outcome is known (#3342).

pf_mutate.py changes programs without knowing what must happen, so it can
only ask for "no crash". Here each program is written with marks that say
where one mutation goes, and the generator knows what that mutation breaks:

    move_free     what ends a value (a `free`, a reset, a clear, ...) moves
                  before the last use of the value
    invert_guard  the condition of a guard is turned around
    le_bound      `i < len` becomes `i <= len`
    break_hash    `hash` counts a field that `equals` leaves out (the mutation
                  is in pf_mutate.known_mutant; no shape uses it yet: the
                  test that must fail needs the helper for the laws of
                  Hashable, #3340)

For every pair the program as written must be accepted, run and print what
the generator computed. The mutant must be killed, in each mode:

    default   no flag: what a user gets
    off       --borrow-check=off: correct, or it stops with a message
    on        --borrow-check=on

by one of the kinds the pair allows for that mode:

    diag   the compiler refuses it with one of the pair's codes
    stop   the program stops with the pair's message (`iron: ...`), and all it
           printed before is a beginning of the right output
    test   `ironc test` fails, by an assertion of the program's own test

Everything else is a survivor:

    silent    it ran to its end (or its test passed)
    wrong     it stopped, after it had printed something wrong
    crash     it died without a message of the runtime
    other     the compiler refused it for another reason, or it stopped with
              another message: the pair does not show what it is meant to
    late      it stopped at run time where a diagnostic is required
    hang      it did not end
    refused   the program as written was refused, or ran wrong

    prog_fuzz.py mutpair IRONC OUTDIR SEED [COUNT] [-j N]
    prog_fuzz.py --gen mutpair SEED

prints the totals and a table by rule and shape, writes them to
OUTDIR/mutpair_summary.json, and keeps for each survivor under OUTDIR/fail/
the program, the mutant and the mutant made smaller (NAME.min.iron). The
seed chooses the shape in turn, so any window of len(SHAPES) seeds has every
shape once. A survivor that has an open issue is in KNOWN: it is counted and
printed, and does not fail the run. Remove the entry with the fix.
"""
import json
import os
import random
import re
import shutil
import subprocess

import pf_mutate
from pf_seg import iron_lit

DIAG, STOP, TEST = 'diag', 'stop', 'test'
MODES = {'default': [], 'off': ['--borrow-check=off'], 'on': ['--borrow-check=on']}

STALE = r'stale pointer dereference'
# (an array of fixed size and a bounded vector say `bounded vector access
# out of bounds`)
BOUNDS = r'out of bounds'

# (rule, regex on the shape, mode, kind) -> issue
KNOWN = [
    # an array of fixed size that a closure or a task captures: the C does
    # not compile
    ('move_free', r'array\..*\.task(\.reuse)?', '*', 'refused', '#1768'),
    # a `heap` binding that a closure or a task captures, given to a pointer
    # parameter: the C does not compile
    ('move_free', r'name\..*\.call\.task(\.reuse)?', '*', 'refused', '#2393'),
]


def known(rule, shape, mode, kind):
    for r, pat, m, k, issue in KNOWN:
        if r == rule and re.fullmatch(pat, shape) and m in (mode, '*') and k == kind:
            return issue
    return None


class Pair:
    """text: the program with its marks (pf_mutate.known_mutant).
    out: the lines it prints. need: mode -> the kinds that kill the mutant.
    codes: the diagnostics that count; stop: regex of the message."""

    def __init__(self, rule, shape, text, out, off, on, codes=(), stop=None, test=False,
                 flags=(), modes=tuple(MODES)):
        self.rule, self.shape, self.text, self.out = rule, shape, text, list(out)
        self.need = {'off': frozenset(off), 'on': frozenset(on),
                     # the default is one of the two (PR #3286 changes which)
                     'default': frozenset(off) | frozenset(on)}
        self.codes, self.stop, self.test = set(codes), stop, test
        self.flags = list(flags)
        # the modes the program as written is accepted in: the checker may
        # refuse a correct program whose correctness it cannot see
        self.modes = modes

    def original(self):
        return pf_mutate.strip_marks(self.text)

    def mutant(self):
        return pf_mutate.known_mutant(self.rule, self.text)


# ------------------------------------------------------------- move_free

LONG = 'a text that does not fit in the value itself, so it has a block'

PARTS = '''object Leg {
    val n: Int
}

object P {
    var hp: Int
    var tag: String
    val leg: Leg
    var xs: [Int]
    init(hp: Int, tag: String) {
        self.hp = hp
        self.tag = tag
        self.leg = Leg(hp + 1)
        self.xs = [hp, hp + 2]
    }
    readonly func look() -> Int {
        return self.hp * 2
    }
}

func show(p: *P) {
    println("show {p.hp} {p.tag}")
}
'''

# How the value is reached. `top`: declarations, `hold`: statements after the
# binding `h`, `path`: what stands for the pointer in the uses. `ptr`: the
# path is a pointer (not the binding itself).
HOLDERS = {
    'name': dict(hold=[], path='h'),
    'pointer': dict(hold=['val q: *P = h'], path='q'),
    'pointer2': dict(hold=['val q0: *P = h', 'val q: *P = q0'], path='q'),
    'field': dict(top='object V {\n    val p: *P\n}\n', hold=['val v = V(h)'], path='v.p'),
    'field2': dict(top='object V {\n    val p: *P\n}\n\nobject W {\n    val v: V\n    val n: Int\n}\n',
                   hold=['val w = W(V(h), 3)'], path='w.v.p'),
    'helper': dict(top='object V {\n    val p: *P\n}\n\nfunc wrap(p: *P) -> V {\n    return V(p)\n}\n',
                   hold=['val v = wrap(h)'], path='v.p'),
    'helper2': dict(top='func same(p: *P) -> *P {\n    return p\n}\n\n'
                        'func twice(p: *P) -> *P {\n    return same(same(p))\n}\n',
                    hold=['val q = twice(h)'], path='q'),
    'method': dict(top='object V {\n    val p: *P\n    func get() -> *P {\n'
                       '        return self.p\n    }\n}\n',
                   hold=['var v = V(h)', 'val q = v.get()'], path='q'),
    'list': dict(hold=['var ps: [*P] = []', 'ps.push(h)', 'ps.push(h)'], path='ps[1]'),
    'array': dict(hold=['val ps: [*P; 2] = [h, h]'], path='ps[1]'),
    'map': dict(hold=['var m = Map[String, *P]()', 'm.put("a", h)', 'val q = m.get("a")'],
                path='q'),
    'optional': dict(hold=['val o: ?*P = h'], path='o', null=True),
    'assigned': dict(top='object V {\n    var p: *P\n    init(p: *P) {\n        self.p = p\n    }\n}\n',
                     hold=['val other = heap P(5, "other")', 'defer free other', 'var v = V(other)',
                           'v.p = h'], path='v.p'),
    'enum': dict(top='enum Slot {\n    Empty,\n    Full(*P)\n}\n',
                 hold=['val s = Slot.Full(h)'], path='x', match='s'),
    'closure': dict(slim=True, hold=['val f = func(n: Int) -> Int { return h.hp + n }'], path=None,
                    use=('println("{f(3)}")', lambda v, t: str(v + 3))),
    'closure_pointer': dict(hold=['val q: *P = h', 'val f = func(n: Int) -> Int { return q.hp + n }'],
                            path=None, use=('println("{f(3)}")', lambda v, t: str(v + 3))),
    'part': dict(hold=['val q: *Leg = h.leg'], path=None,
                 use=('println("{q.n}")', lambda v, t: str(v + 1))),
    'number': dict(hold=['val q: *Int = h.hp'], path=None,
                   use=('println("{q}")', lambda v, t: str(v))),
}

# what the last use does with the path {p}: statement and the line it prints
# (value v, text t)
USES = {
    'field': ('println("{{{p}.hp}}")', lambda v, t: str(v)),
    'text': ('println("{{{p}.tag}}")', lambda v, t: t),
    'nested': ('println("{{{p}.leg.n}}")', lambda v, t: str(v + 1)),
    'method': ('println("{{{p}.look()}}")', lambda v, t: str(v * 2)),
    'call': ('show({p})', lambda v, t: f'show {v} {t}'),
    'sum': ('println("{{{p}.hp + {p}.leg.n}}")', lambda v, t: str(2 * v + 1)),
    'element': ('println("{{{p}.xs[1]}}")', lambda v, t: str(v + 2)),
    'length': ('println("{{{p}.xs.len()}}")', lambda v, t: '2'),
}


def flags_of(r):
    return r.choice(([], [], [], ['--release'], ['--debug'], ['--no-optimize'], ['--debug-build']))


def ind(lines, n=1):
    return ['    ' * n + l for l in lines]


def program(top, body, call='run()'):
    return (top.rstrip('\n') + '\n\n' if top.strip() else '') + \
        'func run() {\n' + '\n'.join(ind(body)) + '\n}\n\nfunc main() {\n    ' + call + '\n}\n'


def free_pair(holder):
    def make(r):
        h = HOLDERS[holder]
        v, t = r.randrange(1, 90), r.choice(['ann', LONG])
        # where the value lives and what ends it
        store = r.choice(['heap', 'heap', 'heap', 'reset', 'restore'])
        body, stop = [], STALE
        if store == 'heap':
            alloc = f'val h = heap P({v}, {iron_lit(t)})'
            end = ['free h']
            again = f'val z = heap P({v + 100}, "again")'
            tail = ['free z']
        else:
            body.append('val a = Arena(4096)')
            if store == 'restore':
                body += ['val at = a.save()']
            alloc = f'val h = heap(in: a, allow_drop_skip: true) P({v}, "ann")'
            t = 'ann'
            end = ['a.reset()'] if store == 'reset' else ['a.restore(at)']
            again = f'val z = heap(in: a, allow_drop_skip: true) P({v + 100}, "again")'
            tail = []
        body += [alloc] + h['hold']
        if h.get('use'):
            use, val = h['use']
            uname = 'own'
        else:
            uname = r.choice(sorted(USES))
            use, val = USES[uname]
            use = use.format(p=h['path'])
        out = []
        lines = [use]
        if h.get('null'):
            lines = [f'if {h["path"]} != null {{', '    ' + use, '}']
        if h.get('match'):
            lines = [f'match {h["match"]} {{', f'    Slot.Full(x) -> {use}',
                     '    Slot.Empty -> println("empty")', '}']
        if r.random() < 0.5:
            body += lines
            out.append(val(v, t))
        where = r.choice(['here', 'here', 'task', 'loop', 'branch', 'defer'])
        if where == 'task' and holder.startswith('closure'):
            where = 'here'   # a task may run a `threadsafe` closure only
        if where == 'here':
            body += ['//@to'] + [l + ' //@keep' for l in lines]
            out.append(val(v, t))
        elif where == 'task':
            body += ['//@to', 'val job = spawn("job") { //@keep'] + \
                [l + ' //@keep' for l in ind(lines)] + ['} //@keep', 'await job //@keep']
            out.append(val(v, t))
        elif where == 'loop':
            n = r.randrange(2, 5)
            k = r.randrange(1, n)
            body += [f'for i in range({n}) {{ //@keep', f'    //@to if i == {k}'] + \
                [l + ' //@keep' for l in ind(lines)] + ['} //@keep']
            out += [val(v, t)] * n
        elif where == 'branch':
            body += [f'val yes = h.hp == {v} //@keep', '//@to if yes'] + \
                [l + ' //@keep' for l in lines]
            out.append(val(v, t))
        else:
            # a deferred use runs at the end of its block, after the free
            body += ['{ //@keep', '    defer { //@keep'] + [l + ' //@keep' for l in ind(lines, 2)] + \
                ['    } //@keep', '    println("in the block")', '    //@to', '} //@keep']
            out += ['in the block', val(v, t)]
        # another value takes the memory: a check that only asks whether the
        # block is in use reads it
        reuse = where in ('here', 'task') and r.random() < 0.6
        body += [l + ' //@free' for l in end]
        if reuse:
            body.append(again + ' //@free')
        body.append('println("done")')
        out.append('done')
        if reuse:
            body += ['println("{z.hp}")'] + tail
            out.append(str(v + 100))
        name = f'{holder}.{store}.{uname}.{where}' + ('.reuse' if reuse else '')
        top = PARTS + '\n' + h.get('top', '')
        if h.get('slim'):
            # a closure may only borrow a value that owns a list (E0328)
            top = top.replace('    var xs: [Int]\n', '').replace('        self.xs = [hp, hp + 2]\n', '')
        return Pair('move_free', name, program(top, body), out, off={DIAG, STOP}, on={DIAG, STOP},
                    codes={'E0375', 'E0376', 'E0377'}, stop=stop, flags=flags_of(r))
    return make


def early(name, body, stop, codes=(), top='', off=(STOP,), on=(DIAG, STOP)):
    """A value that is emptied, taken or removed before its last read."""
    def make(r):
        lines, out = body(r)
        return Pair('move_free', name, program(top, lines), out, off=off, on=on, codes=codes,
                    stop=stop, flags=flags_of(r))
    return make


def e_clear(r):
    n = r.randrange(1, 9)
    k = r.randrange(n)
    t, lit = r.choice([('Int', str), ('String', lambda x: iron_lit(f'{LONG} {x}'))])
    xs = [r.randrange(100) for _ in range(n)]
    end = r.choice(['xs.clear()', 'xs = []', 'val gone = xs.take()',
                    'while xs.len() > 0 { xs.pop() }'])
    lines = [f'var xs: [{t}] = [' + ', '.join(lit(x) for x in xs) + ']', f'var at = {k}',
             '//@to', 'println("{xs[at]}") //@keep', end + ' //@free', 'println("done")']
    return lines, [str(xs[k]) if t == 'Int' else f'{LONG} {xs[k]}', 'done']


def e_bounded(r):
    n = r.randrange(2, 7)
    xs = [r.randrange(100) for _ in range(n)]
    end = r.choice(['xs.clear()', 'xs = []', 'val gone = xs.pop()'])
    lines = [f'var xs: [Int; <={n + r.randrange(3)}] = {xs}', f'var at = {n - 1}', '//@to',
             'println("{xs[at]}") //@keep', end + ' //@free', 'println("done")']
    return lines, [str(xs[-1]), 'done']


def e_map(r):
    end = r.choice(['m.remove("k")', 'm.clear()', 'val gone = m.take()'])
    v = r.randrange(100)
    lines = ['var m = Map[String, Int]()', f'm.put("k", {v})', '//@to',
             'println("{m.get("k")}") //@keep', end + ' //@free', 'println("done")']
    return lines, [str(v), 'done']


def e_optional(r):
    v = r.randrange(100)
    lines = [f'var o: P? = P({v}, "x")', 'if o != null {', '    //@to',
             '    println("{o.hp}") //@keep', '    o = null //@free', '}', 'println("done")']
    return lines, [str(v), 'done']


def e_optional_part(r):
    v = r.randrange(100)
    end = r.choice(['b.o = null', 'val gone = b.o.take()', 'b = Keep(null)'])
    lines = [f'var b = Keep(P({v}, "x"))', 'if b.o != null {', '    val q: *Leg = b.o.leg',
             '    //@to', '    println("{q.n}") //@keep', f'    {end} //@free', '}',
             'println("done")']
    return lines, [str(v + 1), 'done']


def e_weak(r):
    v = r.randrange(100)
    lines = [f'var s: [shared P] = [shared P({v}, "x")]', 'val w = s[0].weak()', '//@to',
             'val back = w.shared() //@keep',
             'assert(back != null, "the object is gone") //@keep',
             'println("alive") //@keep', 's.clear() //@free', 'println("done")']
    return lines, ['alive', 'done']


def e_shared_part(r):
    v = r.randrange(100)
    lines = [f'var s: [shared P] = [shared P({v}, "x")]', 'val q: *Leg = s[0].leg', '//@to',
             'println("{q.n}") //@keep', 's.clear() //@free', 'println("done")']
    return lines, [str(v + 1), 'done']


def e_double(r):
    v = r.randrange(100)
    lines = [f'val h = heap P({v}, "x")', 'println("{h.hp}")', 'val again = h.hp', '//@to',
             'println("{h.tag}") //@keep', 'free h //@free']
    return lines, [str(v), 'x']


def e_slot(r):
    # a pointer to an element of a bounded vector, and the slot emptied
    v = r.randrange(100)
    lines = [f'var b: [Leg; <=3] = [Leg(1), Leg({v})]', 'val q: *Leg = b[1]', '//@to',
             'println("{q.n}") //@keep',
             r.choice(['b.clear()', 'val gone = b.pop()', 'b = [Leg(9)]']) + ' //@free',
             'println("done")']
    return lines, [str(v), 'done']


def e_view(r):
    n = r.randrange(2, 6)
    xs = [r.randrange(100) for _ in range(n)]
    end = r.choice(['xs.clear()', 'xs = []', 'xs.push(5)', 'val gone = xs.take()'])
    lines = [f'var xs = {xs}', 'val v = xs.view()', '//@to',
             f'println("{{v[{n - 1}]}}") //@keep', end + ' //@free', 'println("done")']
    return lines, [str(xs[-1]), 'done']


# ---------------------------------------------------------- invert_guard

def guard(name, make_parts, stop=None, codes=(), top='', off=(STOP,), on=(DIAG, STOP), test=False,
          modes=tuple(MODES)):
    def make(r):
        decl, body, out = make_parts(r)
        full = '\n'.join(x for x in (top, decl) if x)
        text = full + '\n\n' + '\n'.join(body) + '\n' if test else program(full, body)
        return Pair('invert_guard', name, text, out, off=off, on=on, codes=codes, stop=stop,
                    test=test, flags=[] if test else flags_of(r), modes=modes)
    return make


def g_index(r):
    n = r.randrange(1, 9)
    xs = [r.randrange(100) for _ in range(n)]
    cont = r.choice(['[Int]', f'[Int; {n}]', f'[Int; <={n + 2}]', 'View[Int]'])
    at = r.choice([n, n + 1, n + 1000, -1])
    op = r.choice(['xs[i]', 'xs.get(i)' if cont == '[Int]' else 'xs[i]'])
    decl = (f'func pick(xs: {cont}, i: Int) -> Int {{\n'
            '    if i >= 0 and i < xs.len() { //@guard\n'
            f'        return {op} //@keep\n    }} //@keep\n    return -5\n}}')
    ty = '[Int]' if cont.startswith('View') else cont
    k = r.randrange(n)
    return decl, [f'val xs: {ty} = {xs}', f'println("{{pick(xs, {at})}}") //@keep',
                  f'println("{{pick(xs, {k})}}") //@keep'], ['-5', str(xs[k])]


def g_early(r):
    n = r.randrange(1, 9)
    xs = [r.randrange(100) for _ in range(n)]
    k = r.randrange(n)
    decl = ('func pick(xs: [Int], i: Int) -> Int {\n'
            '    if i < 0 or i >= xs.len() { //@guard\n        return -5\n    } //@keep\n'
            '    return xs[i] //@keep\n}')
    return decl, [f'val xs = {xs}', f'println("{{pick(xs, {n + r.randrange(4)})}}") //@keep',
                  f'println("{{pick(xs, {k})}}") //@keep'], ['-5', str(xs[k])]


def g_div(r):
    op = r.choice(['/', '%'])
    a, b = r.randrange(1, 999), r.randrange(1, 9)
    decl = (f'func ratio(a: Int, b: Int) -> Int {{\n    if b != 0 {{ //@guard\n'
            f'        return a {op} b //@keep\n    }} //@keep\n    return -5\n}}')
    return decl, [f'println("{{ratio({a}, 0)}}") //@keep', f'println("{{ratio({a}, {b})}}")'], \
        ['-5', str(a // b if op == '/' else a % b)]


def g_null(r):
    form = r.choice(['block', 'early', 'and'])
    v = r.randrange(100)
    if form == 'block':
        decl = ('func hp(o: P?) -> Int {\n    if o != null { //@guard\n        return o.hp //@keep\n'
                '    } //@keep\n    return -5\n}')
    elif form == 'early':
        decl = ('func hp(o: P?) -> Int {\n    if o == null { //@guard\n        return -5\n'
                '    } //@keep\n    return o.hp //@keep\n}')
    else:
        decl = ('func hp(o: P?) -> Int {\n    if o != null and o.hp >= 0 { //@guard\n'
                '        return o.hp //@keep\n    } //@keep\n    return -5\n}')
    return decl, ['println("{hp(null)}") //@keep', f'println("{{hp(P({v}, "x"))}}")'], ['-5', str(v)]


def g_type(r):
    v = r.randrange(100)
    decl = ('interface Shape {\n    readonly func area() -> Int\n}\n\n'
            'object Sq impl Shape {\n    val side: Int\n'
            '    readonly func area() -> Int {\n        return self.side * self.side\n    }\n}\n\n'
            'object Dot impl Shape {\n    val id: Int\n'
            '    readonly func area() -> Int {\n        return 0\n    }\n}\n\n'
            'func side(s: Shape) -> Int {\n    if s is Sq { //@guard\n        return s.side //@keep\n'
            '    } //@keep\n    return -5\n}')
    return decl, ['println("{side(Dot(1))}") //@keep', f'println("{{side(Sq({v}))}}")'], ['-5', str(v)]


def g_map(r):
    v = r.randrange(100)
    decl = ('func find(m: Map[String, Int], k: String) -> Int {\n    if m.has(k) { //@guard\n'
            '        return m.get(k) //@keep\n    } //@keep\n    return -5\n}')
    return decl, ['var m = Map[String, Int]()', f'm.put("a", {v})',
                  'println("{find(m, "b")}") //@keep', 'println("{find(m, "a")}")'], ['-5', str(v)]


def g_pop(r):
    v = r.randrange(100)
    op = r.choice(['pop()', 'remove(0)'])
    decl = (f'func last(var xs: [Int]) -> Int {{\n    if xs.len() > 0 {{ //@guard\n'
            f'        return xs.{op} //@keep\n    }} //@keep\n    return -5\n}}')
    return decl, ['var none: [Int] = []', f'var one = [{v}]', 'println("{last(none)}") //@keep',
                  'println("{last(one)}")'], ['-5', str(v)]


def g_push(r):
    cap = r.randrange(1, 5)
    decl = (f'func add(var xs: [Int; <={cap}], v: Int) -> Bool {{\n'
            f'    if xs.len() < {cap} {{ //@guard\n        xs.push(v) //@keep\n        return true\n'
            '    } //@keep\n    return false\n}')
    full = list(range(cap))
    return decl, [f'var xs: [Int; <={cap}] = {full}', 'println("{add(xs, 7)}") //@keep',
                  'val gone = xs.pop()', 'println("{add(xs, 8)}")'], ['false', 'true']


def g_slice(r):
    n = r.randrange(2, 9)
    xs = [r.randrange(100) for _ in range(n)]
    what = r.choice(['list', 'view', 'text'])
    if what == 'text':
        s = 'aé漢z'
        decl = ('func head(s: String, n: Int) -> Int {\n    if n <= s.len() { //@guard\n'
                '        return s.substring(0, n).len() //@keep\n    } //@keep\n    return -5\n}')
        return decl, [f'println("{{head("{s}", 5)}}") //@keep', f'println("{{head("{s}", 3)}}")'], \
            ['-5', '3']
    ty, sl = ('[Int]', 'xs[0..n]') if what == 'list' else ('View[Int]', 'xs.slice(0, n)')
    decl = (f'func head(xs: {ty}, n: Int) -> Int {{\n    if n <= xs.len() {{ //@guard\n'
            f'        return {sl}.len() //@keep\n    }} //@keep\n    return -5\n}}')
    return decl, [f'val xs = {xs}', f'println("{{head(xs, {n + 1})}}") //@keep',
                  'println("{head(xs, 2)}")'], ['-5', '2']


def g_text(r):
    s = r.choice(['abc', 'aé漢', LONG])
    n = len(s)
    k = r.randrange(n)
    decl = ('func at(s: String, i: Int) -> String {\n    if i < s.len() { //@guard\n'
            f'        return {r.choice(["s[i]", "s.char_at(i)"])} //@keep\n    }} //@keep\n'
            '    return "none"\n}')
    return decl, [f'println(at("{s}", {n})) //@keep', f'println(at("{s}", {k}))'], ['none', s[k]]


def g_arena(r):
    # freed only by the caller that says so
    v = r.randrange(100)
    decl = ('func finish(var a: Arena, early: Bool) {\n    if early { //@guard\n        a.reset()\n'
            '    } //@keep\n}')
    return decl, ['var a = Arena(4096)', f'val h = heap(in: a, allow_drop_skip: true) P({v}, "x")',
                  'finish(a, false) //@keep', 'println("{h.hp}") //@keep', 'println("done")'], \
        [str(v), 'done']


def g_test(r):
    kind = r.choice(['best', 'count', 'distinct', 'while', 'clamp', 'skip'])
    xs = [r.randrange(1, 100) for _ in range(r.randrange(3, 9))]
    if kind == 'best':
        decl = ('func f(xs: [Int]) -> Int {\n    var best = 0\n    for x in xs {\n'
                '        if x > best { //@guard\n            best = x\n        }\n    }\n    return best\n}')
        want = max(xs)
    elif kind == 'count':
        xs = [2 * x for x in xs] + [3]
        decl = ('func f(xs: [Int]) -> Int {\n    var n = 0\n    for x in xs {\n'
                '        if x % 2 == 0 { //@guard\n            n += 1\n        }\n    }\n    return n\n}')
        want = len(xs) - 1
    elif kind == 'distinct':
        decl = ('func f(xs: [Int]) -> Int {\n    var seen = Set[Int]()\n    var n = 0\n    for x in xs {\n'
                '        if not seen.has(x) { //@guard\n            seen.add(x)\n            n += 1\n'
                '        }\n    }\n    return n\n}')
        want = len(set(xs))
    elif kind == 'while':
        decl = ('func f(xs: [Int]) -> Int {\n    var i = 0\n    var t = 0\n'
                '    while i < xs.len() { //@guard\n        t += xs[i]\n        i += 1\n    }\n    return t\n}')
        want = sum(xs)
    elif kind == 'clamp':
        xs.append(150)
        decl = ('func f(xs: [Int]) -> Int {\n    var t = 0\n    for x in xs {\n        var y = x\n'
                '        if y > 100 { //@guard\n            y = 100\n        }\n        t += y\n    }\n    return t\n}')
        want = sum(min(x, 100) for x in xs)
    else:
        decl = ('func f(xs: [Int]) -> Int {\n    var t = 0\n    for x in xs {\n'
                '        if x == 7 { //@guard\n            continue\n        }\n        t += x\n    }\n    return t\n}')
        xs = [x if x != 7 else 8 for x in xs] + [7]
        want = sum(xs) - 7
    return decl, ['test "f" {', f'    assert_eq(f({xs}), {want})', '}'], []


# -------------------------------------------------------------- le_bound

# element type -> (literal of x, `use` of the element into an Int total)
ELEMS = {
    'Int': (str, 'int({e})'),
    'Float': (lambda x: f'{x}.5', None),
    'String': (lambda x: iron_lit('s' * (x % 40)), None),
    'UInt8': (str, None),
}

# container -> (declaration of xs from literals, the type of a parameter
# that takes it, what gives the length)
def containers(n, spare):
    return {
        'list': ('var xs: [{t}] = [{v}]', '[{t}]'),
        'array': (f'var xs: [{{t}}; {n}] = [{{v}}]', f'[{{t}}; {n}]'),
        'bounded': (f'var xs: [{{t}}; <={n + spare}] = [{{v}}]', f'[{{t}}; <={n + spare}]'),
        'view': ('var xs: [{t}] = [{v}]', 'View[{t}]'),
    }


def bound_pair(cont, elem):
    """Reads each element in a loop on an index: the total, printed after."""
    def make(r):
        n = r.choice([1, 2, 3, 4, 7, 8, 16, 17, 33])
        xs = [r.randrange(100) for _ in range(n)]
        lit = ELEMS[elem][0]
        decl, param = containers(n, r.randrange(3))[cont]
        vals = ', '.join(lit(x) for x in xs)
        term, total = {'Int': ('{e}', sum(xs)), 'UInt8': ('Int({e})', sum(xs)),
                       'Float': ('Int({e} * 2.0)', sum(2 * x + 1 for x in xs)),
                       'String': ('{e}.len()', sum(x % 40 for x in xs))}[elem]
        get = 'xs.get(i)' if cont == 'list' and r.random() < 0.3 else 'xs[i]'
        term = term.format(e=get)
        length = r.choice(['xs.len()', 'n', 'n'])
        loop = ['var i = 0', 'var t = 0'] + (['val n = xs.len()'] if length == 'n' else [])
        form = r.choice(['while', 'while', 'for', 'break'])
        if form == 'while':
            loop += [f'while i < {length} {{ //@bound', f'    t += {term} //@keep', '    i += 1 //@keep',
                     '} //@keep']
        elif form == 'for':
            loop = loop[1:] + [f'for i in range({n + r.randrange(1, 40)}) {{ //@keep',
                               f'    if i < {length} {{ //@bound', f'        t += {term} //@keep',
                               '    } //@keep', '} //@keep']
        else:
            loop += ['while true { //@keep', f'    if not (i < {length}) {{ //@bound', '        break //@keep',
                     '    } //@keep', f'    t += {term} //@keep', '    i += 1 //@keep', '} //@keep']
        t = elem
        if r.random() < 0.5:
            top = (f'func total(xs: {param.format(t=t)}) -> Int {{\n' + '\n'.join(ind(loop)) +
                   '\n    return t\n}')
            body = [decl.format(t=t, v=vals), 'println("{total(xs)}") //@keep']
            where = 'param'
        else:
            top = ''
            body = [decl.format(t=t, v=vals)] + \
                [l.replace('xs[i]', 'w[i]').replace('xs.', 'w.') for l in loop] + \
                ['println("{t}") //@keep'] if cont == 'view' else \
                [decl.format(t=t, v=vals)] + loop + ['println("{t}") //@keep']
            if cont == 'view':
                body.insert(1, 'val w = xs.view()')
            where = 'local'
        return Pair('le_bound', f'read.{cont}.{elem}.{form}.{where}', program(top, body),
                    [str(total)], off={STOP}, on={STOP}, stop=BOUNDS, flags=flags_of(r))
    return make


def write_pair(cont):
    def make(r):
        n = r.choice([1, 2, 4, 5, 8, 16, 31])
        xs = [r.randrange(100) for _ in range(n)]
        decl, _ = containers(n, r.randrange(3))[cont]
        k = r.randrange(1, 9)
        op, f = r.choice([(f'xs[i] = i * {k} //@keep', lambda i, x: i * k),
                          (f'xs[i] += {k} //@keep', lambda i, x: x + k),
                          ('xs[i] = xs[i] * 2 //@keep', lambda i, x: 2 * x)] +
                         ([(f'xs.set(i, {k}) //@keep', lambda i, x: k)] if cont == 'list' else []))
        name = 'xs'
        body = [decl.format(t='Int', v=', '.join(map(str, xs)))]
        if cont == 'view':
            body.append('val w = xs.view_mut()')
            name = 'w'
        body += ['var i = 0', f'while i < {name}.len() {{ //@bound',
                 '    ' + op.replace('xs', name), '    i += 1 //@keep', '} //@keep',
                 'println("{xs[0]} {xs[xs.len() - 1]}") //@keep']
        ys = [f(i, x) for i, x in enumerate(xs)]
        return Pair('le_bound', f'write.{cont}', program('', body), [f'{ys[0]} {ys[-1]}'],
                    off={STOP}, on={STOP}, stop=BOUNDS, flags=flags_of(r))
    return make


def bound_shape(name, parts, top='', stop=BOUNDS, test=False):
    def make(r):
        decl, body, out = parts(r)
        full = '\n'.join(x for x in (top, decl) if x)
        if test:
            return Pair('le_bound', name, full + '\n\n' + '\n'.join(body) + '\n', out,
                        off={TEST}, on={TEST}, test=True)
        return Pair('le_bound', name, program(full, body), out, off={STOP}, on={STOP}, stop=stop,
                    flags=flags_of(r))
    return make


def b_objects(layout):
    def parts(r):
        n = r.choice([1, 3, 8, 17])
        hs = [r.randrange(100) for _ in range(n)]
        term, total = r.choice([('ps[i].n', sum(hs)), ('ps[i].w * 2', sum(2 * (h + 1) for h in hs)),
                                ('both(ps[i])', sum(2 * h + 1 for h in hs))])
        decl = ('object C {\n    var n: Int\n    var w: Int\n    init(n: Int, w: Int) {\n'
                '        self.n = n\n        self.w = w\n    }\n}\n\n'
                'func both(c: *C) -> Int {\n    return c.n + c.w\n}')
        body = [f'var ps: [C{layout}] = []'] + [f'ps.push(C({h}, {h + 1}))' for h in hs] + \
            ['var i = 0', 'var t = 0', 'while i < ps.len() { //@bound', f'    t += {term} //@keep']
        if r.random() < 0.4:
            body.append('    ps[i].w = 0 //@keep')
        body += ['    i += 1 //@keep', '} //@keep', 'println("{t}") //@keep']
        return decl, body, [str(total)]
    return parts


def b_grid(r):
    rows = [[r.randrange(50) for _ in range(r.randrange(1, 6))] for _ in range(r.randrange(1, 4))]
    inner, outer = r.choice([(' //@bound', ''), ('', ' //@bound')])
    keep = ' //@keep'
    body = [f'val g: [[Int]] = {rows}', 'var t = 0', 'var i = 0',
            'while i < g.len() {' + (outer or keep), '    var j = 0',
            '    while j < g[i].len() {' + (inner or keep), '        t += g[i][j] //@keep',
            '        j += 1 //@keep', '    } //@keep', '    i += 1 //@keep', '} //@keep',
            'println("{t}") //@keep']
    return '', body, [str(sum(map(sum, rows)))]


def b_affine(r):
    """The index is not the counter itself: what a bounds check that is
    moved out of the loop has to work out."""
    form = r.choice(['next', 'last', 'pairs', 'offset', 'half', 'slice'])
    n = r.choice([2, 4, 8, 16, 34])
    k = r.randrange(1, 5)
    xs = [r.randrange(100) for _ in range(n)]
    at = {'next': 'i + 1', 'last': 'n - 1 - i', 'pairs': '2 * i + 1', 'offset': 'from + i',
          'half': 'n / 2 + i', 'slice': None}[form]
    cond, count, f = {
        'next': ('i + 1 < n', n - 1, lambda i: i + 1), 'last': ('i < n', n, lambda i: n - 1 - i),
        'pairs': ('i < n / 2', n // 2, lambda i: 2 * i + 1),
        'offset': ('from + i < n', max(0, n - k), lambda i: k + i),
        'half': ('i < n / 2', n // 2, lambda i: n // 2 + i),
        'slice': ('i < n', n, lambda i: i)}[form]
    ty = r.choice(['[Int]', '[Int]', f'[Int; {n}]', f'[Int; <={n + 1}]', 'View[Int]'])
    if form == 'slice':
        ty = '[Int]'
    term = 'xs[i..i + 1].sum()' if form == 'slice' else f'xs[{at}]'
    w = r.choice(['', ' * (i + 1)'])
    decl = (f'func total(xs: {ty}, from: Int) -> Int {{\n    val n = xs.len()\n    var t = 0\n'
            f'    var i = 0\n    while {cond} {{ //@bound\n        t += {term}{w} //@keep\n'
            '        i += 1 //@keep\n    } //@keep\n    return t\n}')
    body = [f'val xs: {"[Int]" if ty == "View[Int]" else ty} = {xs}',
            f'println("{{total(xs, {k})}}") //@keep']
    return decl, body, [str(sum(xs[f(i)] * (i + 1 if w else 1) for i in range(count)))]


def b_square(r):
    n, m = r.randrange(1, 5), r.randrange(1, 6)
    rows = [[r.randrange(50) for _ in range(m)] for _ in range(n)]
    inner, outer = r.choice([('//@bound', '//@keep'), ('//@keep', '//@bound')])
    return '', [f'val g: [[Int; {m}]; {n}] = {rows}', 'var t = 0', 'var i = 0',
                f'while i < {n} {{ {outer}', '    var j = 0', f'    while j < {m} {{ {inner}',
                '        t += g[i][j] //@keep', '        j += 1 //@keep', '    } //@keep',
                '    i += 1 //@keep', '} //@keep', 'println("{t}") //@keep'], \
        [str(sum(map(sum, rows)))]


def b_two(r):
    n = r.choice([1, 4, 9, 16])
    a, b = [[r.randrange(50) for _ in range(n + k)] for k in (3, 0)]
    decl = ('func dot(a: [Int], b: [Int]) -> Int {\n    var t = 0\n    var i = 0\n'
            '    while i < b.len() { //@bound\n        t += a[i] * b[i] //@keep\n'
            '        i += 1 //@keep\n    } //@keep\n    return t\n}')
    return decl, [f'println("{{dot({a}, {b})}}") //@keep'], \
        [str(sum(x * y for x, y in zip(a, b)))]


def b_field(r):
    xs = [r.randrange(100) for _ in range(r.choice([1, 5, 8]))]
    decl = ('object Bag {\n    var items: [Int]\n    init(items: [Int]) {\n'
            '        self.items = items.copy()\n    }\n    readonly func total() -> Int {\n'
            '        var t = 0\n        var i = 0\n        while i < self.items.len() { //@bound\n'
            '            t += self.items[i] //@keep\n            i += 1 //@keep\n        } //@keep\n'
            '        return t\n    }\n}')
    own = r.choice(['val b = Bag(XS)', 'val b = shared Bag(XS)'])
    return decl, [own.replace('XS', str(xs)), 'println("{b.total()}") //@keep'], [str(sum(xs))]


def b_global(r):
    xs = [r.randrange(100) for _ in range(r.choice([1, 5, 8]))]
    ty = r.choice(['[Int]', f'[Int; {len(xs)}]'])
    decl = f'var table: {ty} = {xs}'
    return decl, ['var t = 0', 'var i = 0', 'while i < table.len() { //@bound',
                  '    t += table[i] //@keep', '    i += 1 //@keep', '} //@keep',
                  'println("{t}") //@keep'], [str(sum(xs))]


def b_shared(r):
    xs = [r.randrange(100) for _ in range(r.choice([1, 5, 8]))]
    return '', [f'val xs: shared [Int] = shared {xs}', 'var t = 0', 'var i = 0',
                'while i < xs.len() { //@bound', '    t += xs[i] //@keep', '    i += 1 //@keep',
                '} //@keep', 'println("{t}") //@keep'], [str(sum(xs))]


def b_text(r):
    s = r.choice(['a', 'abc', 'aé漢z', LONG, LONG + ' é'])
    how = r.choice(['chars', 'bytes', 'view'])
    size = {'chars': 's.len()', 'bytes': 's.byte_len()', 'view': 'b.len()'}[how]
    term = {'chars': 's[i].byte_len()', 'bytes': 's.byte_at(i)', 'view': 'Int(b[i])'}[how]
    total = len(s.encode()) if how == 'chars' else sum(s.encode())
    return '', [f'val s = {iron_lit(s)}'] + (['val b = s.bytes()'] if how == 'view' else []) + \
        ['var t = 0', 'var i = 0', f'while i < {size} {{ //@bound', f'    t += {term} //@keep',
         '    i += 1 //@keep', '} //@keep', 'println("{t}") //@keep'], [str(total)]


def b_parallel(r):
    n = r.choice([1, 5, 40])
    xs = [r.randrange(100) for _ in range(n)]
    return 'import atomic', [
        f'val xs = {xs}', 'val t = AtomicInt.new(0)',
        f'for i in range({n + 3}) parallel {{ //@keep', '    if i < xs.len() { //@bound',
        '        t.add(xs[i]) //@keep', '    } //@keep', '} //@keep',
        'println("{t.get()}") //@keep'], [str(sum(xs))]


def b_iface(r):
    n = r.choice([1, 2, 5])
    xs = [r.randrange(100) for _ in range(n)]
    decl = ('interface Shape {\n    readonly func area() -> Int\n}\n\n'
            'object Sq impl Shape {\n    val n: Int\n    readonly func area() -> Int {\n'
            '        return self.n\n    }\n}\n\nobject Two impl Shape {\n    val n: Int\n    val m: Int\n'
            '    readonly func area() -> Int {\n        return self.n + self.m\n    }\n}')
    lit = ', '.join(f'Sq({x})' if i % 2 else f'Two({x}, 1)' for i, x in enumerate(xs))
    ty = r.choice(['[Shape]', f'[Shape; {n}]', f'[Shape; <={n + 1}]'])
    return decl, [f'val ss: {ty} = [{lit}]', 'var t = 0', 'var i = 0',
                  'while i < ss.len() { //@bound', '    t += ss[i].area() //@keep',
                  '    i += 1 //@keep', '} //@keep', 'println("{t}") //@keep'], \
        [str(sum(x + (0 if i % 2 else 1) for i, x in enumerate(xs)))]


def b_test(r):
    kind = r.choice(['sum', 'below', 'rounds'])
    n = r.randrange(2, 30)
    if kind == 'sum':
        decl = ('func f(n: Int) -> Int {\n    var t = 0\n    var i = 0\n    while i < n { //@bound\n'
                '        t += i\n        i += 1\n    }\n    return t\n}')
        want = n * (n - 1) // 2
    elif kind == 'below':
        decl = ('func f(n: Int) -> Int {\n    var t = 0\n    for i in range(40) {\n'
                '        if i < n { //@bound\n            t += 1\n        }\n    }\n    return t\n}')
        want = n
    else:
        decl = ('func f(n: Int) -> Int {\n    var x = 1\n    var c = 0\n    while c < n { //@bound\n'
                '        x = x * 3 % 1009\n        c += 1\n    }\n    return x\n}')
        want = pow(3, n, 1009)
    return decl, ['test "f" {', f'    assert_eq(f({n}), {want})', '}'], []


# ---------------------------------------------------------------- shapes

NULLS = {'E0204'}
SHAPES = [free_pair(h) for h in HOLDERS] + [
    early('list_emptied', e_clear, BOUNDS),
    early('bounded_emptied', e_bounded, BOUNDS),
    early('map_emptied', e_map, r'key not found'),
    early('optional_null', e_optional, None, codes=NULLS, top=PARTS, off=(DIAG,), on=(DIAG,)),
    early('optional_part', e_optional_part, STALE, codes={'E0376', 'E0377'},
          top=PARTS + '\nobject Keep {\n    var o: P?\n    init(o: P?) {\n        self.o = o.copy()\n'
          '    }\n}\n', off=(DIAG, STOP)),
    early('weak', e_weak, r'the object is gone', top=PARTS),
    early('shared_part', e_shared_part, STALE, codes={'E0376'}, top=PARTS),
    early('heap_text', e_double, STALE, codes={'E0375'}, top=PARTS, off=(DIAG, STOP)),
    early('bounded_slot', e_slot, STALE, codes={'E0376', 'E0377'}, top=PARTS),
    early('view', e_view, None, codes={'E0370'}, off=(DIAG,), on=(DIAG,)),
    guard('index', g_index, BOUNDS), guard('index_early', g_early, BOUNDS),
    guard('zero', g_div, r'division by zero|modulo by zero|remainder by zero'),
    guard('null', g_null, codes=NULLS, top=PARTS, off=(DIAG,), on=(DIAG,)),
    guard('type', g_type, codes={'E0219'}, off=(DIAG,), on=(DIAG,)),
    guard('map', g_map, r'key not found'),
    guard('pop', g_pop, r'pop from an empty list|' + BOUNDS),
    guard('push', g_push, r'.'),
    guard('slice', g_slice, r'out of bounds'),
    guard('text', g_text, BOUNDS),
    guard('reset', g_arena, STALE, codes={'E0376'}, top=PARTS, modes=('off',)),
    guard('test', g_test, off=(TEST,), on=(TEST,), test=True),
    guard('test', g_test, off=(TEST,), on=(TEST,), test=True),
] + [bound_pair(c, e) for c in ('list', 'array', 'bounded', 'view') for e in ELEMS] + \
    [write_pair(c) for c in ('list', 'array', 'bounded', 'view')] + [
    bound_shape('objects', b_objects('')), bound_shape('columns', b_objects(', layout: soa')),
    bound_shape('grid', b_grid), bound_shape('affine', b_affine), bound_shape('affine', b_affine),
    bound_shape('square', b_square), bound_shape('two', b_two),
    bound_shape('field', b_field), bound_shape('global', b_global),
    bound_shape('shared', b_shared), bound_shape('text', b_text),
    bound_shape('parallel', b_parallel), bound_shape('interface', b_iface),
    bound_shape('test', b_test, test=True), bound_shape('test', b_test, test=True),
]
# the shapes in an order that mixes the rules, so that a short window has
# some of each
random.Random('mutpair-order').shuffle(SHAPES)


def pair(seed):
    return SHAPES[seed % len(SHAPES)](random.Random(f'mutpair-{seed}'))


# --------------------------------------------------------------- running

def timeout():
    return int(os.environ.get('PF_TIMEOUT', '300'))


def run_program(exe, d):
    try:
        r = subprocess.run([exe], capture_output=True, timeout=timeout(), cwd=d)
    except subprocess.TimeoutExpired:
        return None
    # Windows ends the lines a program prints with CR LF.
    out, err = (b.decode('utf-8', 'replace').replace('\r\n', '\n') for b in (r.stdout, r.stderr))
    return r.returncode, out, err


def judge(ironc, d, name, text, p, mode, check_only=False):
    """What becomes of `text` in `mode`: (kind, detail). The kinds are
    those of the module text, and `clean` for a run to the end with the
    right output."""
    src = os.path.join(d, name + '.iron')
    with open(src, 'w', encoding='utf-8') as f:
        f.write(text)
    flags = MODES[mode]

    def ironc_run(args):
        b, late, log = pf_mutate.run_ironc(ironc, args, d)
        bad = pf_mutate.classify(b, late, log)
        if bad:
            # (a compiler crash, a hang, C that does not compile)
            return None, ('hang' if bad[0] == 'hang' else 'crash', f'ironc: {bad[0]}: {bad[1]}')
        if b.returncode != 0:
            codes = set(re.findall(r'error\[(E\d{4})\]', log))
            # a test that fails has no diagnostic and is not a refusal
            if codes:
                good = codes <= p.codes
                return None, (DIAG if good else 'other', log[-3000:])
        return (b, log), None

    if p.test:
        # (classify asks for a diagnostic of every failure: a failing test
        # has none, so run it apart)
        ok, bad = ironc_run(['check'] + flags + [src])
        if bad or check_only:
            return bad or ('clean', '')
        b, late, log = pf_mutate.run_ironc(ironc, ['test'] + flags + [src], d)
        if late:
            return 'hang', log[-2000:]
        if b.returncode == 0:
            return ('clean', '') if '1 passed, 0 failed' in log else ('other', log[-2000:])
        return (TEST if 'FAILED' in log and '0 passed, 1 failed' in log and 'assert' in log
                else 'other'), log[-2000:]
    exe = os.path.join(d, name + ('.exe' if os.name == 'nt' else '.bin'))
    if os.path.exists(exe):
        os.remove(exe)
    args = ['check'] + flags + [src] if check_only else \
        ['build'] + flags + p.flags + [src, '-o', exe]
    ok, bad = ironc_run(args)
    if bad or check_only:
        return bad or ('clean', '')
    ran = run_program(exe, d)
    if os.path.exists(exe):
        os.remove(exe)
    if ran is None:
        return 'hang', 'the program did not end'
    rc, out, err = ran
    want = '\n'.join(p.out) + '\n'
    detail = f'rc={rc}\n-- printed:\n{out[:1500]}\n-- expected:\n{want[:1500]}\n-- stderr:\n{err[:1500]}'
    if rc == 0:
        return ('clean' if out == want else 'silent'), detail
    if 'iron:' not in err and 'assertion failed' not in err and \
            not (p.stop and re.search(p.stop, err)):
        return 'crash', detail
    if not want.startswith(out):
        return 'wrong', detail
    if p.stop and re.search(p.stop, err):
        return STOP, detail
    return 'other', detail


def verdict(p, mode, kind):
    """None when the mutant is killed as it must be, else the survivor."""
    if kind in p.need[mode]:
        return None
    return {'clean': 'silent', STOP: 'late', DIAG: 'other', TEST: 'other'}.get(kind, kind)


def check_pair(ironc, d, name, p):
    """[(mode, survivor kind, detail)] of one pair, and what killed the
    mutant by mode."""
    os.makedirs(d, exist_ok=True)
    bad, killed = [], {}
    # the program as written: built once, and accepted by the other modes
    for k, mode in enumerate(p.modes):
        kind, detail = judge(ironc, d, name, p.original(), p, mode, check_only=k > 0)
        if kind != 'clean':
            bad.append((mode, 'refused', f'the program as written: {kind}\n{detail}'))
    if bad:
        return bad, killed
    for mode in p.modes:
        kind, detail = judge(ironc, d, name + '_mut', p.mutant(), p, mode)
        killed[mode] = kind
        v = verdict(p, mode, kind)
        if v:
            bad.append((mode, v, detail))
    return bad, killed


def probe(text):
    """The marked program with a failing assertion before the line that the
    mutation changes: it says whether that line runs."""
    out = []
    for l, mark, _ in pf_mutate.marks(text):
        if mark in ('to', 'guard', 'bound'):
            out.append('assert(false, "the mutation is reached")')
        out.append(l)
    return '\n'.join(out)


def minimize(ironc, d, p, mode, kind, tries=400):
    """The smallest marked program found that keeps the pair a pair (the
    program as written runs clean, up to its output) and the mutant's
    outcome, and that still gets to the mutated line. Lines and blocks are
    deleted; the marked lines, which say what the pair is about, stay."""
    d = os.path.join(d, 'min')
    os.makedirs(d, exist_ok=True)
    count = [0]

    def same(lines):
        if count[0] >= tries:
            return False
        count[0] += 1
        q = Pair(p.rule, p.shape, '\n'.join(lines), p.out, p.need['off'], p.need['on'], p.codes,
                 p.stop, p.test, p.flags, p.modes)
        if kind == 'refused':
            k, _ = judge(ironc, d, 'm', q.original(), q, mode, check_only=mode != 'default')
            k0, _ = judge(ironc, d, 'm', q.original(), q, 'off')
            return k not in ('clean', 'silent') and k0 in ('clean', 'silent')
        # what the smaller program prints is what it must print
        src = os.path.join(d, 'o.iron')
        with open(src, 'w', encoding='utf-8') as f:
            f.write(q.original())
        if not p.test:
            exe = os.path.join(d, 'o.bin')
            b, late, log = pf_mutate.run_ironc(ironc, ['build', '--borrow-check=off', src, '-o', exe], d)
            if late or b.returncode != 0:
                return False
            ran = run_program(exe, d)
            if ran is None or ran[0] != 0:
                return False
            q.out = ran[1].splitlines()
        elif judge(ironc, d, 'o', q.original(), q, mode)[0] != 'clean':
            return False
        k, _ = judge(ironc, d, 'm', q.mutant(), q, mode)
        if verdict(q, mode, k) != kind:
            return False
        if kind != 'silent':
            return True
        # a mutant that never gets to its mutation is silent too
        k, detail = judge(ironc, d, 'r', probe(q.text), q, 'off')
        return k == TEST or 'the mutation is reached' in detail

    lines = p.text.split('\n')
    changed = True
    while changed:
        changed = False
        i = 0
        while i < len(lines):
            ends = [i + 1]
            if lines[i].split('//@')[0].rstrip().endswith('{'):
                ends.insert(0, pf_mutate.block_end(lines, i) + 1)
            for e in ends:
                if any('//@' in l for l in lines[i:e]):
                    continue
                if same(lines[:i] + lines[e:]):
                    lines[i:e] = []
                    changed = True
                    break
            else:
                i += 1
    return pf_mutate.known_mutant(p.rule, '\n'.join(lines)) if kind != 'refused' else \
        pf_mutate.strip_marks('\n'.join(lines))


def job(a):
    ironc, outdir, seed, small = a
    p = pair(seed)
    name = f'mutpair_{seed}'
    d = os.path.join(outdir, name)
    bad, killed = check_pair(ironc, d, name, p)
    fails, kept = [], []
    for mode, kind, detail in bad:
        issue = known(p.rule, p.shape, mode, kind)
        fails.append((mode, kind, issue, detail))
        if issue is None:
            kept.append((mode, kind, detail))
    if kept:
        fd = os.path.join(outdir, 'fail')
        os.makedirs(fd, exist_ok=True)
        for ext, text in (('iron', p.original()), ('mutant.iron', p.mutant()),
                          ('marked', p.text)):
            with open(os.path.join(fd, f'{name}.{ext}'), 'w', encoding='utf-8') as f:
                f.write(text)
        with open(os.path.join(fd, f'{name}.txt'), 'w', encoding='utf-8') as f:
            f.write(f'{p.rule} {p.shape} {" ".join(p.flags)}\n')
            for mode, kind, detail in kept:
                f.write(f'\n[{mode}] {kind}\n{detail}\n')
        if small:
            mode, kind, _ = kept[-1] if kept[0][0] == 'default' else kept[0]
            with open(os.path.join(fd, f'{name}.min.iron'), 'w', encoding='utf-8') as f:
                f.write(minimize(ironc, d, p, mode, kind))
    shutil.rmtree(d, ignore_errors=True)
    return seed, p.rule, p.shape, killed, fails


def run(ironc, outdir, seeds, jobs=1):
    small = os.environ.get('PF_MUTPAIR_MIN', '1') != '0'
    os.makedirs(outdir, exist_ok=True)
    # (a busy machine is not a hang)
    os.environ.setdefault('PF_MUTATE_TIMEOUT', '600')
    work = [(ironc, outdir, s, small) for s in seeds]
    if jobs > 1:
        from concurrent.futures import ProcessPoolExecutor
        results = ProcessPoolExecutor(jobs).map(job, work, chunksize=1)
    else:
        results = map(job, work)
    table, bad, survivors, known_n = {}, 0, [], {}
    for seed, rule, shape, killed, fails in results:
        for mode in pair(seed).modes:
            row = table.setdefault(f'{rule} {mode}', {'ran': 0, DIAG: 0, STOP: 0, TEST: 0,
                                                      'known': 0, 'survived': 0})
            row['ran'] += 1
            f = next((x for x in fails if x[0] == mode), None)
            if f:
                row['known' if f[2] else 'survived'] += 1
            elif killed:
                row[killed[mode]] += 1
        new = [f for f in fails if f[2] is None]
        for f in fails:
            if f[2]:
                known_n[f[2]] = known_n.get(f[2], 0) + 1
            survivors.append({'seed': seed, 'rule': rule, 'shape': shape, 'mode': f[0],
                              'kind': f[1], 'issue': f[2]})
        if new:
            bad += 1
            name = f'mutpair_{seed}'
            print(f'mutpair seed {seed}: {rule} {shape}: ' +
                  ', '.join(f'{k} [{m}]' for m, k, _, _ in new), flush=True)
            print('\n'.join('    ' + l for l in new[0][3].splitlines()[:16]), flush=True)
            m = os.path.join(outdir, 'fail', name + '.min.iron')
            if os.path.exists(m):
                print(f'    -- made smaller ({m}):', flush=True)
                with open(m, encoding='utf-8') as f:
                    print('\n'.join('    ' + l.rstrip('\n') for l in f if l.strip()), flush=True)
    print(f'{"mutpair: rule and mode":32}' + ''.join(f'{c:>10}' for c in
          ('ran', DIAG, STOP, TEST, 'known', 'survived')))
    for k, row in sorted(table.items()):
        print(f'{k:32}' + ''.join(f'{row[c]:>10}' for c in
              ('ran', DIAG, STOP, TEST, 'known', 'survived')), flush=True)
    for issue, n in sorted(known_n.items()):
        print(f'mutpair: {n} known survivors of {issue}')
    with open(os.path.join(outdir, 'mutpair_summary.json'), 'w', encoding='utf-8') as f:
        json.dump({'seeds': [min(seeds), max(seeds)], 'table': table, 'survivors': survivors},
                  f, indent=1, sort_keys=True)
    print(f'mutpair: {len(seeds) - bad}/{len(seeds)} pairs ok', flush=True)
    return bad
