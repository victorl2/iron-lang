#!/usr/bin/env python3
"""Taking apart a tuple that has an owner (#2611): what the tuple holds by
how the tuple is reached.

`val (d, k) = t` copies each element of a tuple that has an owner (manual
2.4). A nocopy value has no copy, whether the tuple holds it by value or
keeps it in a list, a map or a set whose copy is made element by element:
E0286. A list, a map, a set or an interface value is not copied implicitly:
E0328. A tuple that nothing else owns moves, and a tuple of values that
copy is copied.

  kind   res        a nocopy object                               E0286
         wrap       an object with a nocopy field                 E0286
         opt        an optional nocopy object                     E0286
         arr        an array of fixed size of nocopy objects      E0286
         hold       an enum with a nocopy payload                 E0286
         tok        an interface with a nocopy implementor        E0286
         list       a list of nocopy objects                      E0286
         map        a map of nocopy values                        E0286
         maplist    a map of lists of nocopy objects              E0286
         desk       an object with a map of nocopy values         E0286
         deskl      an object with a list of nocopy objects       E0286
         optdesk    an optional object with such a map            E0286
         holdl      an enum whose payload is such a list          E0286
         accts      a list of objects that each hold a lock       E0286
         pair       a tuple that holds such an object             E0286
         keeper     an interface whose implementor keeps such
                    a list                                        E0286 or E0328
         ints       a list of numbers                             E0328
         table      a map of numbers                              E0328
         bag        an object with a list of strings              E0328
         num        a number                                      accepted
         text       a String                                      accepted
         plain      an object of a number and a String            accepted
         handle     a shared handle of an object with a map of
                    nocopy values (the copy is another handle)    accepted
  way    local      a `val` binding, taken apart twice
         localvar   a `var` binding, taken apart twice
         param      a parameter
         field      a field of a local object
         selffield  a field of `self`
         handle     a field behind a shared handle
         loopfield  a field of the variable of a `for`
         elemfield  a field of an element of a list
         global     a global, taken apart in a function
         globalval  a global, taken apart by a global `val`
         narrowed   an optional tuple that a null test narrowed
         payload    the payload of an enum, bound by a match arm
         lambda     a binding read by a lambda that a callee only calls
         task       a binding read by a task that is awaited
         generic    a parameter of a generic function
         nested     the tuple is a component of a tuple that is a binding
         call       a call's result                               moves
         literal    a tuple literal                               moves
         tempfield  a field of a call's result: it is copied out of
                    the result, so E0286 for what has no copy
         copy       `t.copy()` of a binding, taken apart: E0286 for
                    what has no copy, a copy of the rest
         copyvalue  `v.copy()` of the value itself, no tuple
         copyfield  `h.copy()` of an object that holds the value
         copyopt    `h.copy()` of an optional such object
         copylist   `vs.copy()` of a list of the value
         copymap    `vs.copy()` of a map of the value
         filter     `vs.filter(f)` of a list of the value
         slice      `vs[0..1]` of a list of the value
         values     `vs.values()` of a map of the value

A cell that must be rejected passes when `ironc check` fails with the code
of its kind and no other error. A cell that must be accepted is checked,
built and run under valgrind: no memory error, no leak, and for the kinds
with a nocopy object each one is dropped exactly once.

Usage: tuple_apart_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--verdicts FILE] [--expect-broken]
--verdicts: writes one line for each cell (name, verdict) and fails nothing:
for comparing two compilers.
--expect-broken: for a compiler without the fix; counts the cells that must
be rejected and are accepted, and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

PRE = '''func note(i: Int) -> String { return "resource number {i}, long enough for the heap" }
nocopy object Res {
    val id: Int
    val note: String
    drop { println("drop {self.id}") }
}
object Wrap {
    val r: Res
    val n: Int
}
object Desk { val xs: Map[Int, Res] }
object DeskL { val xs: [Res] }
enum Hold {
    Has(Res),
    Empty,
}
enum HoldL {
    Has([Res]),
    Empty,
}
interface Shape {
    readonly func size() -> Int
}
nocopy object Tok impl Shape {
    val r: Res
    readonly func size() -> Int { return self.r.id }
}
interface Stock {
    readonly func count() -> Int
}
object Keeper impl Stock {
    val xs: [Res]
    readonly func count() -> Int { return self.xs.len() }
}
object Account {
    val balance: Mutex[Int]
    val owner: String
}
object Bag {
    val items: [String]
    val n: Int
}
object Plain {
    val n: Int
    val s: String
}
func res(i: Int) -> Res { return Res(i, note(i)) }
func open_map(i: Int) -> Map[Int, Res] {
    var m: Map[Int, Res] = Map()
    m.put(i, res(i))
    return m
}
func open_list(i: Int) -> [Res] {
    var xs: [Res] = []
    xs.push(res(i))
    return xs
}
func open_maplist(i: Int) -> Map[Int, [Res]] {
    var m: Map[Int, [Res]] = Map()
    m.put(i, open_list(i))
    return m
}
func open_table(i: Int) -> Map[Int, Int] {
    var m: Map[Int, Int] = Map()
    m.put(i, i)
    return m
}
func opt_res(i: Int) -> Res? { return res(i) }
func opt_desk(i: Int) -> Desk? { return Desk(open_map(i)) }
func mk_tok(i: Int) -> Shape { return Tok(res(i)) }
func mk_keeper(i: Int) -> Stock { return Keeper(open_list(i)) }
func n_opt(r: Res?) -> Int {
    if r != null { return r.id }
    return 0
}
func n_optdesk(d: Desk?) -> Int {
    if d != null { return d.xs.len() }
    return 0
}
func n_hold(h: Hold) -> Int {
    match h {
        Hold.Has(r) -> { return r.id }
        Hold.Empty -> { return 0 }
    }
}
func n_holdl(h: HoldL) -> Int {
    match h {
        HoldL.Has(xs) -> { return xs.len() }
        HoldL.Empty -> { return 0 }
    }
}
func n_pair(p: (Desk, Int)) -> Int {
    return 7
}
'''

# kind: (type, a fresh value holding Res number {i}, an Int read from `d`,
#        the code a place of it must be rejected with or None, whether each
#        Res it holds is dropped once)
KINDS = {
    'res':     ('Res', 'res({i})', 'd.id', 'E0286', True),
    'wrap':    ('Wrap', 'Wrap(res({i}), 2)', 'd.r.id', 'E0286', True),
    'opt':     ('Res?', 'opt_res({i})', 'n_opt(d)', 'E0286', True),
    'arr':     ('[Res; 2]', '[res({i}), res({i} + 100)]', 'd[0].id', 'E0286', True),
    'hold':    ('Hold', 'Hold.Has(res({i}))', 'n_hold(d)', 'E0286', True),
    'tok':     ('Shape', 'mk_tok({i})', 'd.size()', 'E0286', True),
    'list':    ('[Res]', 'open_list({i})', 'd.len()', 'E0286', True),
    'map':     ('Map[Int, Res]', 'open_map({i})', 'd.len()', 'E0286', True),
    'maplist': ('Map[Int, [Res]]', 'open_maplist({i})', 'd.len()', 'E0286', True),
    'desk':    ('Desk', 'Desk(open_map({i}))', 'd.xs.len()', 'E0286', True),
    'deskl':   ('DeskL', 'DeskL(open_list({i}))', 'd.xs.len()', 'E0286', True),
    'optdesk': ('Desk?', 'opt_desk({i})', 'n_optdesk(d)', 'E0286', True),
    'holdl':   ('HoldL', 'HoldL.Has(open_list({i}))', 'n_holdl(d)', 'E0286', True),
    'accts':   ('[Account]', '[Account(Mutex({i}), note({i}))]', 'd.len()', 'E0286', False),
    'pair':    ('(Desk, Int)', '(Desk(open_map({i})), 3)', 'n_pair(d)', 'E0286', True),
    'keeper':  ('Stock', 'mk_keeper({i})', 'd.count()', 'E0286|E0328', True),
    'ints':    ('[Int]', '[{i}, 2, 3]', 'd.len()', 'E0328', False),
    'table':   ('Map[Int, Int]', 'open_table({i})', 'd.len()', 'E0328', False),
    'bag':     ('Bag', 'Bag([note({i})], 1)', 'd.items.len()', 'E0328', False),
    'num':     ('Int', '{i}', 'd', None, False),
    'text':    ('String', 'note({i})', 'd.len()', None, False),
    'plain':   ('Plain', 'Plain({i}, note({i}))', 'd.n', None, False),
    'handle':  ('shared Desk', 'shared Desk(open_map({i}))', 'd.xs.len()', None, True),
}

# way: (declarations, the body of main, whether the tuple has an owner).
# {T} the kind's type, {MK1} and {MK2} two fresh values, {USE} the Int read
# from `d`.
WAYS = {
    'local': ('', '''    val tp = ({MK1}, 5)
    val (d, k) = tp
    println("{{{USE} + k}}")
    if k > 0 {{
        val (d, j) = tp
        println("{{{USE} + j}}")
    }}
''', 'place'),
    'localvar': ('', '''    var tp = ({MK1}, 5)
    val (d, k) = tp
    println("{{{USE} + k}}")
    if k > 0 {{
        val (d, j) = tp
        println("{{{USE} + j}}")
    }}
''', 'place'),
    'param': ('''func apart(tp: ({T}, Int)) -> Int {{
    val (d, k) = tp
    return {USE} + k
}}
''', '''    println("{{apart(({MK1}, 5))}}")
    val tp: ({T}, Int) = ({MK2}, 6)
    println("{{apart(tp)}}")
''', 'place'),
    'field': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
}}
''', '''    val h = Holder(({MK1}, 5), 1)
    val (d, k) = h.t
    println("{{{USE} + k + h.n}}")
''', 'place'),
    'selffield': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
    func apart() -> Int {{
        val (d, k) = self.t
        return {USE} + k
    }}
}}
''', '''    var h = Holder(({MK1}, 5), 1)
    println("{{h.apart() + h.apart()}}")
''', 'place'),
    'handle': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
}}
''', '''    val h = shared Holder(({MK1}, 5), 1)
    val (d, k) = h.t
    println("{{{USE} + k + h.n}}")
''', 'place'),
    'loopfield': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
}}
''', '''    val hs = [Holder(({MK1}, 5), 1), Holder(({MK2}, 6), 2)]
    for h in hs {{
        val (d, k) = h.t
        println("{{{USE} + k + h.n}}")
    }}
''', 'place'),
    'elemfield': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
}}
''', '''    val hs = [Holder(({MK1}, 5), 1), Holder(({MK2}, 6), 2)]
    val (d, k) = hs[1].t
    println("{{{USE} + k + hs.len()}}")
''', 'place'),
    'global': ('''val gt: ({T}, Int) = ({MK1}, 5)
func apart() -> Int {{
    val (d, k) = gt
    return {USE} + k
}}
''', '''    println("{{apart() + apart()}}")
''', 'place'),
    'globalval': ('''val gt: ({T}, Int) = ({MK1}, 5)
val (gd, gk) = gt
''', '''    println("{{gk}}")
''', 'place'),
    'narrowed': ('''func maybe(i: Int) -> ({T}, Int)? {{
    if i > 0 {{ return ({MK1}, 5) }}
    return null
}}
''', '''    val tp = maybe(1)
    if tp != null {{
        val (d, k) = tp
        println("{{{USE} + k}}")
    }}
''', 'place'),
    'payload': ('''enum Parcel {{
    Full(({T}, Int)),
    None,
}}
''', '''    val p = Parcel.Full(({MK1}, 5))
    match p {{
        Parcel.Full(t) -> {{
            val (d, k) = t
            println("{{{USE} + k}}")
        }}
        Parcel.None -> {{ println("none") }}
    }}
''', 'place'),
    'lambda': ('''func twice(f: func() -> Int) -> Int {{ return f() + f() }}
''', '''    val tp = ({MK1}, 5)
    val n = twice(func() -> Int {{
        val (d, k) = tp
        return {USE} + k
    }})
    println("{{n}}")
''', 'place'),
    'task': ('', '''    val tp = ({MK1}, 5)
    val job = spawn("apart") {{
        val (d, k) = tp
        return {USE} + k
    }}
    val n = await job
    println("{{n}}")
''', 'place'),
    'generic': ('''func second[X](tp: (X, Int)) -> Int {{
    val (d, k) = tp
    return k
}}
''', '''    val tp: ({T}, Int) = ({MK1}, 5)
    println("{{second[{T}](tp) + second[{T}](tp)}}")
''', 'place'),
    'nested': ('', '''    val tp = (({MK1}, 4), 5)
    val (t, k) = tp
    val (d, j) = t
    println("{{{USE} + k + j}}")
''', 'place'),
    'copy': ('', '''    val tp = ({MK1}, 5)
    val (d, k) = tp.copy()
    println("{{{USE} + k}}")
    if k > 0 {{
        val (d, j) = tp.copy()
        println("{{{USE} + j}}")
    }}
''', 'copy'),
    'call': ('''func make(i: Int) -> ({T}, Int) {{ return ({MK1}, i) }}
''', '''    val (d, k) = make(5)
    println("{{{USE} + k}}")
''', 'moves'),
    'literal': ('', '''    val (d, k) = ({MK1}, 5)
    println("{{{USE} + k}}")
''', 'moves'),
    'tempfield': ('''object Holder {{
    val t: ({T}, Int)
    val n: Int
}}
func hold(i: Int) -> Holder {{ return Holder(({MK1}, 5), i) }}
''', '''    val (d, k) = hold(1).t
    println("{{{USE} + k}}")
''', 'tempfield'),
    'copyvalue': ('', '''    val v: {T} = {MK1}
    val d = v.copy()
    println("{{{USE}}}")
''', 'copy'),
    'copyfield': ('''object Holder {{
    val v: {T}
    val n: Int
}}
''', '''    val h = Holder({MK1}, 1)
    val g = h.copy()
    println("{{g.n + h.n}}")
''', 'copy'),
    'copyopt': ('''object Holder {{
    val v: {T}
    val n: Int
}}
func maybe(i: Int) -> Holder? {{
    if i > 0 {{ return Holder({MK1}, 1) }}
    return null
}}
''', '''    val h = maybe(1)
    val g = h.copy()
    if g != null {{ println("{{g.n}}") }}
''', 'copy'),
    'copylist': ('', '''    val vs: [{T}] = [{MK1}, {MK2}]
    val ws = vs.copy()
    println("{{ws.len() + vs.len()}}")
''', 'copy'),
    'filter': ('', '''    val vs: [{T}] = [{MK1}, {MK2}]
    val ws = vs.filter(func(v: {T}) -> Bool {{ return true }})
    println("{{ws.len() + vs.len()}}")
''', 'copy'),
    'slice': ('', '''    val vs: [{T}] = [{MK1}, {MK2}]
    val ws = vs[0..1]
    println("{{ws.len() + vs.len()}}")
''', 'copy'),
    'values': ('', '''    var vs: Map[Int, {T}] = Map()
    vs.put(1, {MK1})
    val ws = vs.values()
    println("{{ws.len() + vs.len()}}")
''', 'copy'),
    'copymap': ('', '''    var vs: Map[Int, {T}] = Map()
    vs.put(1, {MK1})
    val ws = vs.copy()
    println("{{ws.len() + vs.len()}}")
''', 'copy'),
}

# Cells that fail for a reason that is not the rule of this matrix, with
# the code they fail with: the program cannot be written, so there is
# nothing to take apart.
OTHER = {
    # a list cannot hold tuples
    ('pair', 'copylist'): 'E0202', ('pair', 'filter'): 'E0202', ('pair', 'slice'): 'E0202',
    ('pair', 'values'): 'E0202',
    # a list of interface values has no slice
    ('tok', 'slice'): 'E0202|E0286', ('keeper', 'slice'): 'E0202|E0286',
}


def program(kind, way):
    typ, mk, use, _code, _once = KINDS[kind]
    decls, body, _mode = WAYS[way]
    f = dict(T=typ, MK1=mk.format(i=1), MK2=mk.format(i=2), USE=use)
    return PRE + decls.format(**f) + 'func main() {\n' + body.format(**f) + '}\n'


def expected(kind, way):
    """The codes a cell may be rejected with, or None when it is accepted."""
    if (kind, way) in OTHER:
        return OTHER[(kind, way)]
    code = KINDS[kind][3]
    mode = WAYS[way][2]
    if mode == 'place':
        return code
    # A field of a call's result is copied out of it, and copy() copies:
    # only what has no copy is refused.
    if mode in ('tempfield', 'copy') and code and 'E0286' in code:
        return 'E0286'
    return None


def codes_of(text):
    return sorted(set(re.findall(r'error\[(E\d+)\]', text)))


def run_one(job):
    ironc, d, name, src, want, once, valgrind, verdicts = job
    path = os.path.join(d, 'p.iron')
    with open(path, 'w') as f:
        f.write(src)
    try:
        c = subprocess.run([ironc, 'check', '--borrow-check=off', path], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return name, 'timeout', 'check'
    got = codes_of(c.stdout + c.stderr)
    if c.returncode != 0:
        verdict = 'rejected ' + ','.join(got)
        if verdicts:
            return name, 'verdict', verdict
        if want is None:
            return name, 'rejected', verdict
        if not got or any(g not in want.split('|') for g in got):
            return name, 'other error', f'{verdict}, wanted {want}'
        return name, 'ok', ''
    if want is not None and not verdicts:
        return name, 'accepted', f'wanted {want}'
    exe = os.path.join(d, 'p.out')
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                           timeout=300, cwd=d)
    except subprocess.TimeoutExpired:
        return name, 'timeout', 'build'
    if b.returncode != 0:
        tail = (b.stdout + b.stderr).strip().splitlines()[-3:]
        return name, ('verdict' if verdicts else 'build failed'), 'build failed ' + ' | '.join(tail)
    cmd = [exe]
    if valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=97', '--leak-check=full',
               '--errors-for-leak-kinds=definite,indirect'] + cmd
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'timeout', 'run'
    drops = re.findall(r'^drop (\d+)$', r.stdout, re.M)
    twice = sorted(set(x for x in drops if drops.count(x) > 1))
    problem = ''
    if r.returncode != 0:
        problem = f'exit {r.returncode} ' + ' | '.join(r.stderr.strip().splitlines()[:2])
    elif twice:
        problem = 'dropped more than once: ' + ','.join(twice)
    elif once and not drops:
        problem = 'no drop ran'
    if verdicts:
        return name, 'verdict', 'accepted ' + (problem or 'clean')
    if problem:
        return name, 'run', problem
    return name, 'ok', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--verdicts', default='')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    valgrind = not a.no_valgrind and shutil.which('valgrind') is not None
    if not a.no_valgrind and not valgrind:
        print('tuple_apart_matrix SKIPPED (no valgrind)')
        return 0
    work = a.keep or tempfile.mkdtemp(prefix='tuple_apart_matrix_')
    os.makedirs(work, exist_ok=True)
    jobs = []
    rejects = accepts = 0
    for kind in KINDS:
        for way in WAYS:
            name = f'{kind}_{way}'
            if a.only not in name:
                continue
            want = expected(kind, way)
            rejects += want is not None
            accepts += want is None
            d = os.path.join(work, name)
            os.makedirs(d, exist_ok=True)
            jobs.append((os.path.abspath(a.ironc), d, name, program(kind, way), want,
                         KINDS[kind][4], valgrind, bool(a.verdicts)))
    failed = []
    broken = 0
    lines = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        for name, status, detail in pool.map(run_one, jobs):
            if status == 'ok':
                continue
            if status == 'verdict':
                lines.append(f'{name} {detail}')
                continue
            if a.expect_broken and status == 'accepted':
                broken += 1
                continue
            failed.append((name, status, detail))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    if a.verdicts:
        with open(a.verdicts, 'w') as f:
            f.write('\n'.join(lines) + '\n')
        for name, status, detail in failed:
            print(f'{name}: {status}: {detail}')
        print(f'tuple_apart_matrix: {len(lines)} verdicts written')
        return 0
    for name, status, detail in failed:
        print(f'FAIL {name}: {status}: {detail}')
    if a.expect_broken:
        print(f'tuple_apart_matrix: {broken} of {rejects} cells that must be rejected are '
              f'accepted, {len(failed)} other failures')
        return 0 if broken > 0 and not failed else 1
    if failed:
        print(f'tuple_apart_matrix FAILED: {len(failed)} of {len(jobs)} cells')
        return 1
    if not a.only and (rejects < 250 or accepts < 100):
        print(f'tuple_apart_matrix FAILED: only {rejects} rejected and {accepts} accepted cells')
        return 1
    print(f'tuple_apart_matrix OK ({rejects} rejected, {accepts} accepted and clean)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
