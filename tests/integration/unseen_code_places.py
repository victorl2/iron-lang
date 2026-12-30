#!/usr/bin/env python3
"""A program for every place where code runs that the code around it cannot
see into (src/analyzer/unseen_code.h, #2219).

Two rules of the checker end what a null check found at those places: the
narrowing of a `var` parameter, which is the caller's variable (#2219), and
the narrowing of a field path that other code may write (#2080). For every
kind of node that unseen_code.h gives a class that runs code, PLACES holds
at least one program text that puts a node of that kind between the check
and the read. Each is tried in every form of the rule (a `var` parameter,
a field path through a shared handle, a field of a `var` parameter and a
field of a `var` local, #1838) and must be

  - rejected without the checker, with --borrow-check=on and with
    --borrow-check=strict, with the code named (E0204, or E0377 for an
    operand used in place), and with one error only without the checker;
  - accepted in the three modes once the place is taken out and the rest
    is left as it was, so that the place is what ends the check.

The test fails when unseen_code.h gives such a class to a kind that has no
program here, and when a program here is for a kind that has no such
class: a new place that runs code comes with its program.

Usage: unseen_code_places.py IRONC REPO_ROOT
"""
import concurrent.futures
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

RUNNING = {'IRON_UNSEEN_ALWAYS', 'IRON_UNSEEN_BY_VALUE', 'IRON_UNSEEN_LATER',
           'IRON_UNSEEN_AGAIN', 'IRON_UNSEEN_METHOD'}
MODES = ['--borrow-check=off', '--borrow-check=on', '--borrow-check=strict']

# What every program declares. `reset()` is the code the function cannot
# see into: it assigns null to the caller's variable (the global `gp`) and
# to the field the path names (through the global handle `gh`).
COMMON = '''object P {
    var n: Int
    init(n: Int) { self.n = n }
}
object H {
    var p: P?
    init() { self.p = P(3) }
}
object O { val h: shared H }
var gp: P? = null
var gh: shared H? = null
func reset() -> Int {
    gp = null
    val h = gh
    if h != null { h.p = null }
    return 1
}
patch object String {
    readonly func clear_slot() -> Int { return reset() }
}
object M {
    var k: Int
    init() {
        self.k = reset()
    }
    func go() { self.k = reset() }
}
object T {
    var k: Int
    init(k: Int) { self.k = k }
    copy { self.k = reset() }
    drop { self.k = reset() }
    readonly func to_string() -> String {
        return "T{reset()}"
    }
}
enum E {
    A(T),
    B
}
enum N {
    A(Int),
    B
}
'''

# kind -> [(label, lines before the check, lines of the place, code)]. The
# place holds READ where the read stands inside it (a loop); otherwise the
# read follows it.
PLACES = {
    'IRON_NODE_CALL': [('a call', '', 'reset()', 'E0204')],
    'IRON_NODE_METHOD_CALL': [
        ('a user patch on a String', 'val s = "a"', 'val i = s.clear_slot()', 'E0204'),
        ('a list argument', 'val a = ["x"]', 'val joined = "-".join(a)', 'E0204'),
        ('a call in an argument', 'val s = "a"', 'val r = s.repeat(reset())', 'E0204'),
        ('a method call', 'var m = M()', 'm.go()', 'E0204'),
    ],
    'IRON_NODE_AWAIT': [
        ('an await', 'val job = spawn("job") { return 1 }', 'val r = await job', 'E0204'),
    ],
    'IRON_NODE_SLICE': [('a slice', 'val nums = [1, 2, 3]', 'val part = nums[0..2]', 'E0204')],
    'IRON_NODE_HEAP': [('a heap value', '', 'val b = heap M()', 'E0204')],
    'IRON_NODE_RC': [('a shared value', '', 'val s = shared M()', 'E0204')],
    'IRON_NODE_WEAK_RC_NULL': [
        ('an empty weak handle', '', 'var w: weak M = weak null', 'E0204'),
    ],
    'IRON_NODE_COMPTIME': [('a comptime value', '', 'val c = comptime twice(2)', 'E0204')],
    'IRON_NODE_CONSTRUCT': [('a construction', '', 'val m = M()', 'E0204')],
    'IRON_NODE_ENUM_CONSTRUCT': [
        ('an enum value', 'val t = T(1)', 'val e = E.A(t)', 'E0204'),
    ],
    'IRON_NODE_ARRAY_LIT': [('a list literal', 'val t = T(1)', 'val ts = [t]', 'E0204')],
    'IRON_NODE_MATCH_EXPR': [
        ('a value match', 'val e = E.A(T(1))',
         'val z = match e {\n    E.A(u) -> u.k\n    else -> 0\n}', 'E0204'),
    ],
    'IRON_NODE_FREE': [('a free', 'val b = heap T(1)', 'free b', 'E0204')],
    'IRON_NODE_VAL_DECL': [('a val of a copied value', 'val t = T(1)', 'val u = t', 'E0204')],
    'IRON_NODE_VAR_DECL': [('a var of a copied value', 'val t = T(1)', 'var u = t', 'E0204')],
    'IRON_NODE_ASSIGN': [
        ('an assignment that replaces a value', 'val t = T(1)\nvar u = T(2)', 'u = t', 'E0204'),
        ('an assignment through another name', '', 'gp = null', 'E0204'),
    ],
    'IRON_NODE_MATCH': [
        ('a match that binds a payload', 'val e = E.A(T(1))\nvar z = 0',
         'match e {\n    E.A(u) -> { z = u.k }\n    else -> { z = 1 }\n}', 'E0204'),
    ],
    'IRON_NODE_INTERP_STRING': [
        ('an object in a string', 'val t = T(1)', 'val s = "{t}"', 'E0204'),
    ],
    'IRON_NODE_BINARY': [
        ('a comparison of enum values', 'val a = N.A(1)\nval b = N.B', 'val same = a == b',
         'E0204'),
    ],
    'IRON_NODE_LAMBDA': [('a closure value', '', 'val g = func() { println("g") }', 'E0204')],
    'IRON_NODE_DEFER': [
        ('an inner block with a defer', 'var c = true', 'if c {\n    defer { c = false }\n}',
         'E0204'),
    ],
    'IRON_NODE_SPAWN': [('a spawn', '', 'spawn("job") { println("job") }', 'E0204')],
    'IRON_NODE_WHILE': [
        ('a while loop', 'var i = 0', 'while i < 2 {\n    READ\n    i += 1\n}', 'E0204'),
    ],
    'IRON_NODE_FOR': [
        ('a for loop', 'val nums = [1, 2]', 'for x in nums {\n    READ\n}', 'E0204'),
    ],
}

# A kind that has a class that runs code and no program: why, and a program
# that shows it (kind -> (reason, lines before the check, place, the error
# the place is today)). Only a list, a fixed array, a String and a view
# take a subscript, and reading an element of one runs nothing; a
# subscript of anything else would hash and compare a key, and ends the
# check. When the language gains one, the program below stops being an
# error and this entry becomes a program in PLACES.
NO_PROGRAM = {
    'IRON_NODE_INDEX': ('no subscript that runs code can be written',
                        'var counts = Map[String, Int]()', 'val one = counts["a"]', 'E0202'),
}

# The same place in the forms of the rule: (name, parameters, the checked
# place, main, what the function declares first).
FORMS = [
    ('var parameter', 'var p: P?', 'p', '    gp = P(3)\n    f(gp)\n', ''),
    ('field path', 'o: O', 'o.h.p',
     '    val h = shared H()\n    gh = h\n    f(O(h))\n', ''),
    ('field of a var parameter', 'var q: H', 'q.p', '    var h = H()\n    f(h)\n', ''),
    ('field of a var local', '', 'q.p', '    f()\n', 'var q = H()'),
]


def indent(text, by):
    return ''.join(' ' * by + line + '\n' for line in text.split('\n') if line)


def program(form, before, place):
    _, params, checked, main, decl = form
    before = decl + '\n' + before if decl else before
    read = f'println("{{{checked}.n}}")'
    if 'READ' in place:
        body = place.replace('READ', read)
    else:
        body = (place + '\n' if place else '') + read
    return (COMMON + 'func twice(n: Int) -> Int { return n * 2 }\n'
            + f'func f({params}) {{\n' + indent(before, 4)
            + f'    if {checked} != null {{\n' + indent(body, 8) + '    }\n}\n'
            + 'func main() {\n' + main + '}\n')


def without(place):
    """The program with the place taken out: a loop keeps its body run
    once, written without the loop."""
    if 'READ' not in place:
        return ''
    lines = place.split('\n')
    return '\n'.join(l.strip() for l in lines[1:-1])


def classes(root):
    src = open(os.path.join(root, 'src', 'analyzer', 'unseen_code.h')).read()
    found = dict(re.findall(r'case (IRON_NODE_[A-Z0-9_]+):\s*return (IRON_UNSEEN_[A-Z_]+);', src))
    if len(found) < 50:
        sys.exit(f'FAIL: only {len(found)} kinds read from unseen_code.h')
    return found


def check(ironc, path, mode):
    cmd = [ironc, 'check', path] + ([mode] if mode else [])
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return None, 'timeout'
    out = r.stdout + r.stderr
    return r.returncode, out


def run_case(args):
    ironc, work, idx, kind, label, form, before, place, code = args
    fails = []
    name = f'{kind.lower()}_{idx}_{form[0].replace(" ", "_")}'
    with_path = os.path.join(work, name + '.iron')
    open(with_path, 'w').write(program(form, before, place))
    for mode in MODES:
        rc, out = check(ironc, with_path, mode)
        errors = re.findall(r'^error\[(E\d+)\]', out or '', re.M)
        where = f'{label}, {form[0]} ({mode or "default"})'
        if rc == 0:
            fails.append(f'accepted: {where}: {with_path}')
        elif code not in errors:
            fails.append(f'no {code}: {where}: {with_path}\n{out}')
        elif '--borrow-check=off' in mode and len(errors) != 1:
            fails.append(f'{len(errors)} errors: {where}: {with_path}\n{out}')
    ctl_path = os.path.join(work, name + '_without.iron')
    open(ctl_path, 'w').write(program(form, before, without(place)))
    for mode in MODES:
        rc, out = check(ironc, ctl_path, mode)
        if rc != 0:
            fails.append(f'rejected without the place: {label}, {form[0]} '
                         f'({mode or "default"}): {ctl_path}\n{out}')
    return fails


def scalar_calls(ironc, work):
    path = os.path.join(work, 'scalar_methods.iron')
    with open(path, 'w') as f:
        f.write('''object Row {
    var tag: String?
    init() { self.tag = "open" }
}
func describe(row: Row) -> String {
    if row.tag != null and row.tag.len() > 0 {
        return "#" + row.tag
    }
    return ""
}
func show(var tag: String?, n: Int, b: Bool, x: Float) {
    if tag != null {
        val converted = n.to_uint8_or(0)
        println("{n.to_string()} {b.to_string()} {x.to_fixed(1)} {tag.upper()} {tag.len()}")
    }
}
func main() {
    var row = Row()
    println(describe(row))
    if row.tag != null {
        println("{row.tag.upper()} ({row.tag.len()})")
    }
    show(row.tag, 2, true, 1.5)
}
''')
    exe = os.path.join(work, 'scalar_methods')
    for mode in MODES:
        subprocess.run([ironc, 'build', mode, path, '-o', exe], check=True)
        out = subprocess.check_output([exe], text=True)
        if out != '#open\nOPEN (4)\n2 true 1.5 OPEN 4\n':
            sys.exit(f'{mode}: scalar methods printed {out!r}')


def scalar_parameters(root):
    """Keep new ways a scalar method might run caller code under review."""
    scalar = r'(?:String|Bool|U?Int(?:8|16|32|64)?|Float(?:32|64)?)'
    other = []
    for path in (Path(root) / 'src/stdlib').glob('*.iron'):
        text = path.read_text()
        for match in re.finditer(r'^patch object (' + scalar + r')\s*\{(.*?)^\}', text, re.M | re.S):
            owner, body = match.groups()
            for name, params in re.findall(r'\bfunc (\w+)(?:\[.*?\])?\s*\(([^)]*)\)', body):
                for param in params.split(','):
                    if param.strip() and not re.fullmatch(scalar, param.partition(':')[2].strip()):
                        other.append((owner, name, param.strip()))
    # join already takes a list and ends a check, as its PLACES case requires.
    if other != [('String', 'join', 'parts: [String]')]:
        sys.exit(f'check scalar methods for calls of user code: {other}')


def main():
    ironc, root = sys.argv[1], sys.argv[2]
    scalar_parameters(root)
    table = classes(root)
    fails = []
    for kind, cls in sorted(table.items()):
        if cls in RUNNING and not PLACES.get(kind) and kind not in NO_PROGRAM:
            fails.append(f'{kind} is {cls} in unseen_code.h and has no program in PLACES')
    for kind in sorted(PLACES):
        if table.get(kind) not in RUNNING:
            fails.append(f'PLACES has a program for {kind}, which is '
                         f'{table.get(kind, "not classified")} in unseen_code.h')
    work = tempfile.mkdtemp(prefix='unseen_places_')
    scalar_calls(ironc, work)
    for kind, (reason, before, place, code) in sorted(NO_PROGRAM.items()):
        if PLACES.get(kind) or table.get(kind) not in RUNNING:
            fails.append(f'NO_PROGRAM lists {kind}, which has a program or no class that runs code')
        path = os.path.join(work, kind.lower() + '_no_program.iron')
        open(path, 'w').write(program(FORMS[0], before, place))
        rc, out = check(ironc, path, '--borrow-check=off')
        if rc == 0 or code not in re.findall(r'^error\[(E\d+)\]', out or '', re.M):
            fails.append(f'{kind}: "{reason}" no longer holds, the place is not {code}: '
                         f'write its program in PLACES: {path}\n{out}')
    cases = []
    for kind in sorted(PLACES):
        for idx, (label, before, place, code) in enumerate(PLACES[kind]):
            for form in FORMS:
                cases.append((ironc, work, idx, kind, label, form, before, place, code))
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for res in pool.map(run_case, cases):
            fails.extend(res)
    for f in fails:
        print('FAIL ' + f)
    if fails:
        print(f'{len(fails)} failure(s); programs kept in {work}')
        return 1
    import shutil
    shutil.rmtree(work, ignore_errors=True)
    print(f'unseen_code_places OK ({len(PLACES)} kinds, {len(cases)} programs rejected in '
          f'three modes and accepted without the place)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
