#!/usr/bin/env python3
"""A copy a caller makes for the callee's sake is the caller's to hand over
only if it stays in the program (#4253).

    keep_move_held_matrix.py IRONC [--jobs N] [--expect-failures]

An argument read from a place the function does not own is copied for the
call (call.hold_for, #2050), and the copy is taken out again where the callee
changes no such place. The owning form of the callee (keep_move.c) took the
bytes in that slot as its own: with the copy gone they were the buffers of
the place, which both owners freed.

KINDS are the values, ORIGINS the places the argument is read from, CALLEES
what the callee does with its parameter: some change nothing (the copy goes),
some change a global (it stays). Each program takes the value, replaces the
place, and prints both. It must print what the same program prints when it is
written with the value bound to a name first, which is worked out here, with
no memory error and no leak under valgrind. The checker is off and on.
`--expect-failures` is for a compiler without the fix: it wants some.
"""
import os
import resource
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

DECLS = '''enum En { Empty, Some([String]) }
enum Two { None2, Pair(String, [Int]) }
enum Tree { Leaf, Node(String, Tree) }
object Box1 {
    val e: En
    val n: Int
    init(e: En, n: Int) { self.e = e.copy()
        self.n = n }
}
object Box2 {
    val es: [En; 1]
    init(e: En) { self.es = [e.copy()] }
}
object OptTree {
    val t: Tree?
    init(s: String) { self.t = Tree.Node(s, Tree.Leaf) }
}
object Plain {
    val s: String
    val k: Int
    init(s: String, k: Int) { self.s = s
        self.k = k }
}
func t_en(e: En) -> String { match e { Some(l) -> { return l[0].copy() }
    Empty -> { return "-" } } }
func t_two(e: Two) -> String { match e { Pair(s, l) -> { return "{s}{l[0]}" }
    None2 -> { return "-" } } }
func t_tree(e: Tree) -> String { match e { Node(s, r) -> { return s.copy() }
    Leaf -> { return "-" } } }
func t_opt(t: Tree?) -> String {
    if t == null { return "-" }
    return t_tree(t)
}
'''
# name: (type, a value made with the text {t}, the text of a value {v})
KINDS = {
    'fixed_enum': ('[En; 2]', '[En.Some([{t}]), En.Empty]', 't_en({v}[0])'),
    'bounded_enum': ('[En; <=2]', '[En.Some([{t}]), En.Empty]', 't_en({v}[0])'),
    'fixed_two': ('[Two; 2]', '[Two.Pair({t}, [7]), Two.None2]', 't_two({v}[0])'),
    'nested_enum': ('[[En; 1]; 2]', '[[En.Some([{t}])], [En.Empty]]', 't_en({v}[0][0])'),
    'object_enum': ('Box1', 'Box1(En.Some([{t}]), 3)', 't_en({v}.e)'),
    'object_array': ('Box2', 'Box2(En.Some([{t}]))', 't_en({v}.es[0])'),
    'object_tree': ('OptTree', 'OptTree({t})', 't_opt({v}.t)'),
    'enum': ('En', 'En.Some([{t}])', 't_en({v})'),
    'tree': ('Tree', 'Tree.Node({t}, Tree.Leaf)', 't_tree({v})'),
    'fixed_string': ('[String; 2]', '[{t}, {t}]', '{v}[1]'),
    'bounded_string': ('[String; <=2]', '[{t}, {t}]', '{v}[1]'),
    'fixed_object': ('[Plain; 2]', '[Plain({t}, 1), Plain({t}, 2)]', '{v}[1].s'),
    'fixed_lists': ('[[String]; 2]', '[[{t}], [{t}]]', '{v}[1][0]'),
    'plain': ('Plain', 'Plain({t}, 1)', '{v}.s'),
    'list': ('[String]', '[{t}]', '{v}[0]'),
}
# name: (statements before, loop header, the argument, the place replaced)
ORIGINS = {
    'global': ('', '', 'ga', 'ga'),
    'field': ('', '', 'gh.v', 'gh.v'),
    'element': ('', '', 'gs[0]', 'gs[0]'),
    'behind_handle': ('', '', 'sh.v', 'sh.v'),
    'get': ('', '', 'gs.get(0)', 'gs[0]'),
    'copied': ('val c = ga.copy()\n', '', 'c', 'ga'),
    'for': ('', 'for e in gs', 'e', 'gs[0]'),
    'local': ('var b = mk("old")\n', '', 'b', 'b'),
    'local_element': ('var ls = [mk("old"), mk("old")]\n', '', 'ls[0]', 'ls[0]'),
}
# name: (the call given the argument, what it gives: the value or a default)
CALLEES = {
    'returned': ('f_returned({a})', 'old'),
    'bound': ('f_bound({a})', 'old'),
    'passed_on': ('f_passed({a})', 'old'),
    'method': ('gm.m_returned({a})', 'old'),
    'kept_if': ('f_if({a}, yes)', 'old'),
    'kept_if_not': ('f_if({a}, no)', 'other'),
    'two': ('f_two({a}, mk("x"))', 'old'),
    'same_twice': ('f_two({a}, {a})', 'old'),
    'changes': ('f_changes({a})', 'old'),
    'pushed': ('f_pushed({a})', 'old'),
    'changes_if_not': ('f_changes_if({a}, no)', 'other'),
}


def program(kind):
    ty, make, show = KINDS[kind]
    out = ['import os\n', DECLS, f'''val one = OS.cpu_count()
val yes = one > 0
val no = one < 0
func mk(s: String) -> {ty} {{
    val t = "{{s}} text that is long enough to be on the heap"
    return {make.format(t="t")}
}}
func say(o: {ty}) {{ println({show.format(v="o")}) }}
object H {{
    var v: {ty}
    init() {{ self.v = mk("old") }}
}}
object M {{
    val n: Int
    init() {{ self.n = 0 }}
    func m_returned(o: {ty}) -> {ty} {{ return o.copy() }}
}}
var gm = M()
var ga: {ty} = mk("old")
var gh = H()
var gs: [{ty}] = [mk("old")]
val sh = shared H()
var kept: [{ty}] = []
func f_returned(o: {ty}) -> {ty} {{ return o.copy() }}
func f_bound(o: {ty}) -> {ty} {{
    val x = o.copy()
    return x
}}
func f_passed(o: {ty}) -> {ty} {{ return f_returned(o) }}
func f_if(o: {ty}, q: Bool) -> {ty} {{
    if q {{ return o.copy() }}
    return mk("other")
}}
func f_two(o: {ty}, p: {ty}) -> {ty} {{
    say(p)
    return o.copy()
}}
func f_changes(o: {ty}) -> {ty} {{
    count = count + 1
    kept.clear()
    return o.copy()
}}
func f_pushed(o: {ty}) -> {ty} {{
    kept.push(o.copy())
    return kept[0].copy()
}}
func f_changes_if(o: {ty}, q: Bool) -> {ty} {{
    kept.clear()
    if q {{ return o.copy() }}
    return mk("other")
}}
var count = 0
func reset() {{
    ga = mk("old")
    gh.v = mk("old")
    gs[0] = mk("old")
    sh.v = mk("old")
    kept.clear()
}}
''']
    arms, want = [], {}
    for o, (before, loop, arg, place) in ORIGINS.items():
        for c, (call, gives) in CALLEES.items():
            name = f'{o}_{c}'
            # A list cannot be replaced while its own loop runs: the place is
            # replaced after the loop.
            take = f'val r = {call.format(a=arg)}\n'
            if loop:
                body = f'var r = mk("none")\n{loop} {{ r = {call.format(a=arg)} }}\n'
            else:
                body = before + take
            out.append(f'func c_{name}() {{\nreset()\n{body}{place} = mk("new")\nsay(r)\nsay({place})\n}}\n')
            arms.append(f'    println("# {name}")\n    c_{name}()\n')
            lines = {'two': ['x'], 'same_twice': ['old']}.get(c, []) + [gives, 'new']
            want[name] = [f'{x} text that is long enough to be on the heap' + ('7' if kind == 'fixed_two' else '')
                          for x in lines]
    out.append('func main() {\n' + ''.join(arms) + '}\n')
    return ''.join(out), want


def build(ironc, work, kind, mode):
    d = os.path.join(work, f'{kind}_{mode}')
    os.mkdir(d)
    text_, want = program(kind)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(text_)
    r = subprocess.run([ironc, 'build', 'p.iron', '-o', 'p', f'--borrow-check={mode}'], cwd=d,
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f'{kind} {mode}: does not build\n{(r.stdout + r.stderr)[:3000]}')
    return d, want


def run(d):
    """What each cell printed, and what valgrind says of the whole run."""
    r = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite,indirect',
                        '--error-exitcode=99', './p'], cwd=d, capture_output=True, text=True, errors='replace')
    got = {}
    for line in r.stdout.splitlines():
        if line.startswith('# '):
            name = line[2:]
            got[name] = []
        elif got:
            got[name].append(line)
    return r.returncode, got, r.stderr[:1500]


def main(argv):
    ironc = os.path.abspath(argv[1])
    jobs = int(argv[argv.index('--jobs') + 1]) if '--jobs' in argv else 2
    control = '--expect-failures' in argv
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    cells = wrong = programs = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(jobs) as pool:
        def one(km):
            d, want = build(ironc, work, *km)
            return km, want, run(d)
        for (kind, mode), want, (rc, got, err) in pool.map(one, [(k, m) for k in KINDS for m in ('off', 'on')]):
            bad = [c for c in want if got.get(c) != want[c]]
            cells += len(want)
            wrong += len(bad)
            if not bad and rc == 0:
                continue
            programs += 1
            print(f'{kind}, checker {mode}: exit {rc}, {len(bad)} of {len(want)} cells print something else')
            if not control:
                for c in bad[:5]:
                    print(f'  {c}: {got.get(c)} and not {want[c]}')
                print(err)
    print(f'{cells} cells in {2 * len(KINDS)} programs: {wrong} cells print something else, {programs} programs fail')
    return programs == 0 if control else programs != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
