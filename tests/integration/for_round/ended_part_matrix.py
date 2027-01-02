#!/usr/bin/env python3
"""A part of the element with a `drop` block replaced under the `for` loop
that reads it (#2392): the checker refuses what the run stops.

An object of numbers with a `drop` block owns no memory. Replacing one in the
element of the round ends the value the loop variable has a copy of, and the
program stops there (iron_lent_guard_round, #2382). The rule for the variable
(note_loop in borrow_operands.c) reports it, E0377, when the variable is read
after the change.

One program for each combination that makes sense of

  place    a local list, an array of fixed size, a bounded vector, a global, a
           `shared` list, a field, the inner list of a nest of two loops
  element  the object itself, an object that holds it, an interface value, one
           two levels down, an optional one, one beside a String, one in an
           array of the element; `plain`, the same without a `drop` block,
           and `number`, a number beside it
  change   the part or the element replaced, a method, null
  route    written in the body, a `var` parameter given the element, one given
           the list, a function that names the global, a lambda a call runs
  when     before the variable is read, after it, in an `if` before it, before
           a `break`

Each is checked, and built with the checker off and run. The oracle is the
run: a program that stops is E0377 in `on` and in `strict`, and one that runs
to its end is accepted in both. KNOWN are the cells that differ, each with its
reason; one that no longer does fails as well.

  ended_part_matrix.py IRONC WORKDIR [-j N] [--stride N] [--only SUBSTRING]
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

DECLS = '''nocopy object Token {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func read() -> Int { return self.n }
    drop { println("drop {self.n}") }
}
nocopy object Plain {
    var n: Int
    init(n: Int) { self.n = n }
}
interface Shape {
    readonly func area() -> Int
    func renew(i: Int)
}
object Small impl Shape {
    var tok: Token
    var k: Int
    init(i: Int) {
        self.tok = Token(i)
        self.k = i
    }
    readonly func area() -> Int { return self.tok.read() }
    func renew(i: Int) { self.tok = Token(i) }
}
object Wrap {
    var s: Small
    init(i: Int) { self.s = Small(i) }
}
object Opt {
    var t: Token?
    init(i: Int) { self.t = Token(i) }
}
object Mix {
    var name: String
    var tok: Token
    init(i: Int) {
        self.name = "a name too long to be kept inline, number {i}"
        self.tok = Token(i)
    }
}
object Arr {
    var ts: [Small; 1]
    init(i: Int) { self.ts = [Small(i)] }
}
object Bare {
    var tok: Plain
    init(i: Int) { self.tok = Plain(i) }
}
'''

# element: type, constructor, read of the variable, changes of the place {p}
ELEMS = {
    'token': ('Token', 'Token', 's.n', {'whole': '{p} = Token(9)'}),
    'small': ('Small', 'Small', 's.area()', {
        'part': '{p}.tok = Token(9)', 'method': '{p}.renew(9)', 'whole': '{p} = Small(9)'}),
    'iface': ('Shape', 'Small', 's.area()', {'method': '{p}.renew(9)'}),
    'wrap': ('Wrap', 'Wrap', 's.s.area()', {
        'part': '{p}.s.tok = Token(9)', 'method': '{p}.s.renew(9)', 'holder': '{p}.s = Small(9)'}),
    'opt': ('Opt', 'Opt', 's.t != null', {'part': '{p}.t = Token(9)', 'null': '{p}.t = null'}),
    'mix': ('Mix', 'Mix', 's.tok.n', {'part': '{p}.tok = Token(9)'}),
    'arr': ('Arr', 'Arr', 's.ts[0].area()', {
        'part': '{p}.ts[0].tok = Token(9)', 'method': '{p}.ts[0].renew(9)'}),
    'plain': ('Bare', 'Bare', 's.tok.n', {'part': '{p}.tok = Plain(9)', 'whole': '{p} = Bare(9)'}),
    'number': ('Small', 'Small', 's.area()', {'part': '{p}.k = 9'}),
}
PLACES = ('list', 'fixed', 'bounded', 'global', 'shared', 'field', 'nest')
ROUTES = ('direct', 'element', 'list', 'named', 'lambda')
WHENS = ('before', 'after', 'if', 'break')


def program(place, elem, change, route, when):
    ty, ctor, read, changes = ELEMS[elem]
    act = changes[change]
    a, b = f'{ctor}(1)', f'{ctor}(2)'
    decls = ''
    over, at, whole, list_type = 'xs', 'xs[0]', 'xs', f'[{ty}]'
    push = f'    xs.push({a})\n    xs.push({b})\n'
    setup = f'    var xs: [{ty}] = []\n' + push
    if place == 'fixed':
        list_type = f'[{ty}; 2]'
        setup = f'    var xs: {list_type} = [{a}, {b}]\n'
    elif place == 'bounded':
        list_type = f'[{ty}; <= 2]'
        setup = f'    var xs: {list_type} = []\n' + push
    elif place == 'global':
        decls = f'var xs: [{ty}] = []\n'
        setup = push
    elif place == 'shared':
        list_type = f'shared [{ty}]'
        setup = f'    val xs: {list_type} = shared []\n' + push
    elif place in ('field', 'nest'):
        decls = f'object Hold {{\n    var xs: [{ty}]\n    init() {{ self.xs = [] }}\n}}\n'
        if place == 'field':
            over, at, whole = 'h.xs', 'h.xs[0]', 'h.xs'
            setup = '    var h = Hold()\n' + push.replace('xs.', 'h.xs.')
        else:
            over, at, whole = 'r.xs', 'hs[0].xs[0]', 'hs[0].xs'
            setup = '    var hs: [Hold] = []\n    hs.push(Hold())\n' + push.replace('xs.', 'hs[0].xs.')
    if route == 'direct':
        act = act.format(p=at)
    elif route == 'element':
        decls += f'func change(var e: {ty}) {{ {act.format(p="e")} }}\n'
        act = f'change({at})'
    elif route == 'list':
        var = '' if place == 'shared' else 'var '
        decls += f'func change({var}l: {list_type}) {{ {act.format(p="l[0]")} }}\n'
        act = f'change({whole})'
    elif route == 'named':
        if place != 'global':
            return None
        decls += f'func change() {{ {act.format(p=at)} }}\n'
        act = 'change()'
    else:
        decls += 'func run(f: func() -> Void) { f() }\n'
        act = f'run(func() {{ {act.format(p=at)} }})'
    show = f'println("read {{{read}}}")'
    if when == 'before':
        body = [act, show]
    elif when == 'after':
        body = [show, act]
    elif when == 'if':
        setup = '    var n = 0\n' + setup
        body = [f'if n == 0 {{ {act} }}', 'n += 1', show]
    else:
        setup = '    var n = 0\n' + setup
        body = [show, 'n += 1', 'if n == 1 {', f'    {act}', '    break', '}', show]
    ind = '        '
    loop = f'    for s in {over} {{\n'
    close = '    }\n'
    if place == 'nest':
        ind, loop, close = ' ' * 12, '    for r in hs {\n        for s in r.xs {\n', '        }\n    }\n'
    return (DECLS + decls + 'func main() {\n' + setup + loop +
            ''.join(ind + l + '\n' for l in body) + close + '    println("end")\n}\n')


def known(place, elem, change, route, when):
    """Cells whose verdict is not what the run does: (verdict, run)."""
    # The round of a loop over a list of interface values keeps its guard
    # past the last read of the variable: a stop with nothing to protect (#4241).
    if elem == 'iface' and when in ('after', 'break') and place not in ('fixed', 'bounded'):
        return ('accepted', 'stops')
    # A loop over an array of fixed size or a bounded vector of interface
    # values: a callee's change counts for the rounds still to come as well.
    if elem == 'iface' and when == 'after' and place in ('fixed', 'bounded') and route in ('element', 'list'):
        return ('E0377', 'runs')
    return None


def run(cmd, limit=120):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=limit)


def one(job):
    ironc, work, cell, text = job
    name = '-'.join(cell)
    src = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + ('.exe' if os.name == 'nt' else '.bin'))
    with open(src, 'w') as f:
        f.write(text)
    verdicts = []
    for mode in ('on', 'strict'):
        p = run([ironc, 'check', '--borrow-check=' + mode, src])
        codes = set(re.findall(r'error\[(E\d+)\]', p.stdout + p.stderr))
        verdicts.append('accepted' if p.returncode == 0 else
                        'E0377' if codes == {'E0377'} else 'other ' + ' '.join(sorted(codes)))
    p = run([ironc, 'build', '--borrow-check=off', src, '-o', exe])
    if p.returncode != 0:
        codes = set(re.findall(r'error\[(E\d+)\]', p.stdout + p.stderr))
        # An error of every build: nothing is accepted, in any mode.
        if codes == {'E0377'} and verdicts == ['E0377', 'E0377']:
            return name, 'always', None
        return name, 'bad', 'does not build: ' + (p.stdout + p.stderr)[:400]
    p = run(['sh', '-c', 'ulimit -c 0; exec "$0"', exe], 30)
    out = p.stdout + p.stderr
    os.remove(exe)
    if p.returncode == 0 and 'end\n' in out:
        ran = 'runs'
    elif 'was released' in out or 'is in use' in out:
        ran = 'stops'
    else:
        return name, 'bad', f'exit {p.returncode}: {out[:400]}'
    want = known(*cell)
    if want:
        ok = verdicts == [want[0]] * 2 and ran == want[1]
        return name, 'known', None if ok else f'a known cell changed: {verdicts}, {ran}'
    ok = verdicts == (['E0377'] * 2 if ran == 'stops' else ['accepted'] * 2)
    return name, ran, None if ok else f'check says {verdicts}, the program {ran}'


def main():
    args = sys.argv[1:]
    ironc, work = args[0], args[1]
    opt = dict(zip(args[2::2], args[3::2]))
    os.makedirs(work, exist_ok=True)
    cells = [(p, e, c, r, w) for p in PLACES for e in ELEMS for c in ELEMS[e][3]
             for r in ROUTES for w in WHENS if program(p, e, c, r, w)]
    cells = [c for c in cells if opt.get('--only', '') in '-'.join(c)][::int(opt.get('--stride', 1))]
    with ThreadPoolExecutor(int(opt.get('-j', 4))) as ex:
        results = list(ex.map(one, [(os.path.abspath(ironc), work, c, program(*c)) for c in cells]))
    count, bad = {}, 0
    for name, kind, why in results:
        count[kind] = count.get(kind, 0) + 1
        if why:
            bad += 1
            print(f'FAIL {name}: {why}')
    print(f'{len(results)} programs: ' + ', '.join(f'{v} {k}' for k, v in sorted(count.items())))
    if bad or not results:
        print(f'for_round_ended_part_matrix FAILED ({bad})')
        return 1
    print('for_round_ended_part_matrix OK')
    return 0


sys.exit(main())
