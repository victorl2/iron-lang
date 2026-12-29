#!/usr/bin/env python3
"""What a `for` variable reads does not depend on how an interface is laid out (#2359).

The variable of `for x in xs` is the bytes of the element. An interface
value in those bytes holds its implementor inline when the implementor is
small or is the only one the program constructs, and behind a pointer (a
cell) when it is large and another implementor is constructed. A method
that changes the value where the element keeps it, run under the round,
was seen by the variable in the second layout (it shared the cell with the
element) and not in the first. The round of a loop over a list and the
copy a loop over an array of fixed size or a bounded vector takes now read
such a value out of a copy of its cell, so the variable reads what the
element had in every layout.

This writes one program for every combination that makes sense of

  kind    how the interface value lies in the element: a field, an
          optional field, an element of a fixed array in a field, a field
          of an object in a field, the field of an implementor of another
          interface (two cells), the element itself; and what the large
          implementor owns beside its name: nothing, a `Box`, a list
  loop    what is looped over: a list in a field of `self`, behind a
          `shared` handle, a `var` parameter, a view of it, a list given
          to a lambda that loops; an array of fixed size and a bounded
          vector in a field of `self`, an array given to a lambda; a fixed
          array that is a part of the variable of an outer loop (`part`)
  target  the element of the round under way (`own`) or of the next one
  exit    the round runs to its end, or the loop is left in its first
          round with `break` (every copy of a cell the loop took for the
          rounds that did not run is freed)
  layout  `small`: the element holds the small implementor, the large one
          is constructed elsewhere; `only`: it holds the large one, the
          only one constructed (inline); `spare`: it holds the large one
          and the small one is constructed elsewhere (behind a pointer)

builds each without the checker and runs it under valgrind with leak
checking. The three layouts of a combination print the same lines, those
of the model:

  - the variable of the round under way reads the name the element had
    when the round started (a loop over a list) or when the loop started
    (a loop over an array, which reads a copy of the whole array);
  - the element of a list of interface values is not a copy: it reads
    what the method left, in every layout (#2327).

An interface with an implementor that has a `drop` block or holds a lock
(kinds `dropimpl` and `lockimpl`) is read the same way: the cell is
copied, bytes only, and the cell it was copied from is guarded for the
round (#2891). An implementor that holds an object declared `nocopy`
(kind `nocopy`) cannot be copied: the round records the bytes of the
element (an implementor that lies in them) or the cell where the element
keeps it, and a method that changes such an implementor there while the
round reads it stops the program, in both layouts (#2391, #2891). The
model of those programs: the element of the round under way, or every
element the copy of an array has still to give, changed with the large
implementor in it, stops with "an object that is in use was changed";
the small implementor holds no such object and reads as above.

  cell_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                 [--expect-unkept]

--expect-unkept is for a compiler from before the change: the programs
that print other lines are counted and are not failures.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

N = 2


def name_len(i):
    return len(f'name number {i} long enough for the heap')


def shapes(extra_field, extra_init, extra_member):
    """The interface and its two implementors; `Wide` is the large one."""
    pad = 'abcdefghijkl'
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
var drops: Int = 0
interface Shape {{
    readonly func size() -> Int
    func rename(s: String)
}}
object Circle impl Shape {{
    var tag: String
    init(s: String) {{ self.tag = s }}
    readonly func size() -> Int {{ return self.tag.upper().len() }}
    func rename(s: String) {{ self.tag = s }}
}}
object Wide impl Shape {{
    var tag: String
{extra_field}{"".join(f"    var {c}: Int{chr(10)}" for c in pad)}    init(s: String) {{
        self.tag = s
{extra_init}{"".join(f"        self.{c} = 0{chr(10)}" for c in pad)}    }}
    readonly func size() -> Int {{ return self.tag.upper().len() }}
    func rename(s: String) {{ self.tag = s }}
{extra_member}}}
func osz(s: Shape?) -> Int {{
    if s != null {{ return s.size() }}
    return 0
}}
'''


PLAIN = ('', '', '')
TOKEN = '''nocopy object Token {
    var n: Int
    init(n: Int) { self.n = n }
}
'''
HOLDER = '''object Holder {
    var shape: Shape
    var n: Int
    init(i: Int) {
        self.shape = IMPL(name(i))
        self.n = i
    }
}
'''
# kind -> (what `Wide` holds beside its name, declarations, element type,
#          constructor of the element with id {i}, read of the variable,
#          change of the element `{at}` to the name of id {v})
KINDS = {
    'field': (PLAIN, HOLDER, 'Holder', 'Holder({i})', 'x.shape.size()', '{at}.shape.rename(name({v}))'),
    'opt': (PLAIN, '''object Holder {
    var shape: Shape?
    var n: Int
    init(i: Int) {
        self.shape = IMPL(name(i))
        self.n = i
    }
    func ren(v: Int) {
        val nm = name(v)
        if self.shape != null { self.shape.rename(nm) }
    }
}
''', 'Holder', 'Holder({i})', 'osz(x.shape)', '{at}.ren({v})'),
    'vec': (PLAIN, '''object Holder {
    var shapes: [Shape; 2]
    var n: Int
    init(i: Int) {
        self.shapes = [IMPL(name(i)), IMPL(name(i))]
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.shapes[1].size()', '{at}.shapes[1].rename(name({v}))'),
    'nested': (PLAIN, HOLDER + '''object Outer {
    var h: Holder
    var note: String
    init(i: Int) {
        self.h = Holder(i)
        self.note = name(i)
    }
}
''', 'Outer', 'Outer({i})', 'x.h.shape.size()', '{at}.h.shape.rename(name({v}))'),
    # The implementor of `Shape` holds a value of another interface, whose
    # large implementor is behind a cell of its own.
    'frame': (PLAIN, '''interface Tag {
    readonly func len() -> Int
    func set(s: String)
}
object TagCircle impl Tag {
    var t: String
    init(s: String) { self.t = s }
    readonly func len() -> Int { return self.t.upper().len() }
    func set(s: String) { self.t = s }
}
object TagWide impl Tag {
    var t: String
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    var i: Int
    var j: Int
    var k: Int
    var l: Int
    init(s: String) {
        self.t = s
        self.a = 0
        self.b = 0
        self.c = 0
        self.d = 0
        self.e = 0
        self.f = 0
        self.g = 0
        self.h = 0
        self.i = 0
        self.j = 0
        self.k = 0
        self.l = 0
    }
    readonly func len() -> Int { return self.t.upper().len() }
    func set(s: String) { self.t = s }
}
object Frame impl Shape {
    var inner: Tag
    var p: Int
    init(i: Int) {
        self.inner = TagIMPL(name(i))
        self.p = 0
    }
    readonly func size() -> Int { return self.inner.len() }
    func rename(s: String) { self.inner.set(s) }
}
object Holder {
    var shape: Shape
    var n: Int
    init(i: Int) {
        self.shape = Frame(i)
        self.n = i
    }
}
TAGSPARE''', 'Holder', 'Holder({i})', 'x.shape.size()', '{at}.shape.rename(name({v}))'),
    'iface': (PLAIN, '', 'Shape', 'IMPL(name({i}))', 'x.size()', '{at}.rename(name({v}))'),
    # What the cell owns is kept from the copy: the cell of a box and the
    # buffer of a list are pinned, the name is counted.
    'boximpl': (('    var bx: Box[Int]\n', '        self.bx = Box(1)\n', ''), HOLDER, 'Holder', 'Holder({i})',
                'x.shape.size()', '{at}.shape.rename(name({v}))'),
    'listimpl': (('    var items: [Int]\n', '        self.items = [1, 2]\n', ''), HOLDER, 'Holder', 'Holder({i})',
                 'x.shape.size()', '{at}.shape.rename(name({v}))'),
    # A part whose release runs code or gives a resource back: the cell
    # is copied all the same, and guarded where the element keeps it.
    'dropimpl': (('', '', '    drop { drops = drops + 1 }\n'), HOLDER, 'Holder', 'Holder({i})',
                 'x.shape.size()', '{at}.shape.rename(name({v}))'),
    'lockimpl': (('    var m: Mutex[Int]\n', '        self.m = Mutex(1)\n', ''), HOLDER, 'Holder', 'Holder({i})',
                 'x.shape.size()', '{at}.shape.rename(name({v}))'),
    # An object declared `nocopy` in the large implementor: not copied,
    # and changing the implementor under the round stops the program.
    'nocopy': (('    var tok: Token\n', '        self.tok = Token(1)\n', ''), TOKEN + HOLDER, 'Holder',
               'Holder({i})', 'x.shape.size()', '{at}.shape.rename(name({v}))'),
}
STOP = 'an object that is in use was changed'
LOOPS = ('list', 'handle', 'param', 'view', 'lambda', 'array', 'bvec', 'arraylambda', 'part')
# The loops that read a copy of the whole array, taken when the loop starts.
ARRAYS = ('array', 'bvec', 'arraylambda')
LAYOUTS = ('small', 'only', 'spare')
TARGETS = ('own', 'next')
EXITS = ('end', 'break')


def program(kind, loop, target, exit_, layout):
    wide, decls, ty, mk, read, change = KINDS[kind]
    impl = 'Circle' if layout == 'small' else 'Wide'
    spare = {'only': '', 'spare': 'Circle', 'small': 'Wide'}[layout]
    decls = decls.replace('IMPL', impl)
    decls = decls.replace('TAGSPARE', f'var tspare: Tag = Tag{spare}(name(0))\n' if spare else '')
    mk = mk.replace('IMPL', impl)
    els = ', '.join(mk.format(i=i + 1) for i in range(N))
    cty = {'array': f'[{ty}; {N}]', 'arraylambda': f'[{ty}; {N}]', 'bvec': f'[{ty}; <= 4]'}.get(loop, f'[{ty}]')
    at = {'handle': 'store.inner.xs[t]', 'param': 'given[t]'}.get(loop, 'store.xs[t]')
    leave = '                if i == 1 { break }\n' if exit_ == 'break' else ''
    body = f'''                hook(i)
                i = i + 1
                println("{{{read}}}")
{leave}'''
    if loop in ('lambda', 'arraylambda'):
        run = f'''    func run() {{ run_lambda() }}
}}
func run_lambda() {{
    if true {{
        val hook = store.hook
        val f = func(ys: {cty}) {{
            var i = 0
            for x in ys {{
{body}            }}
        }}
        f(store.xs)
    }}'''
    elif loop == 'part':
        # The inner loop is over a part of the variable of the outer one.
        run = f'''    func run() {{
        val hook = self.hook
        var i = 0
        for h in self.xs {{
            for x in h.shapes {{
                hook(i)
                println("{{x.size()}}")
{leave}            }}
            i = i + 1
        }}
    }}'''
    else:
        over = {'handle': 'self.inner.xs', 'param': 'xs', 'view': 'self.xs.view()'}.get(loop, 'self.xs')
        run = f'''    func run({'var xs: [' + ty + ']' if loop == 'param' else ''}) {{
        val hook = self.hook
        var i = 0
        if true {{
            for x in {over} {{
{body}            }}
        }}
    }}'''
    t = 'i' if target == 'own' else f'(i + 1) % {N}'
    return f'''{shapes(*wide)}{decls}{f"var spare: Shape = {spare}(name(0)){chr(10)}" if spare else ""}object Inner {{
    var xs: {cty}
    init() {{ self.xs = [{els}] }}
}}
object Store {{
    var xs: {cty}
    var inner: shared Inner
    var hook: func(Int) -> Void
    init() {{
        self.xs = [{els}]
        self.inner = shared Inner()
        self.hook = func(i: Int) {{}}
    }}
{run}
}}
var store = Store()
var given: [{ty}] = [{els}]
func change(i: Int) {{
    val t = {t}
    {change.format(at=at, v='(10 + i)')}
}}
func main() {{
    store.hook = change
    store.run({'given' if loop == 'param' else ''})
}}
'''


def expected(kind, loop, target, exit_, layout):
    """The lines the program prints, and whether it then stops."""
    # the name each element has, by the id it was last given
    state = [i + 1 for i in range(N)]
    lines = []
    if loop == 'part':
        # Each element of the list holds two shapes; the hook of every
        # inner round renames the second one of the element it targets.
        # The inner loop reads the copy it took of the array in the
        # variable of the outer round.
        both = [[i + 1, i + 1] for i in range(N)]
        for r in range(N):
            at_start = list(both[r])
            for k in range(2):
                both[r if target == 'own' else (r + 1) % N][1] = 10 + r
                lines.append(str(name_len(at_start[k])))
                if exit_ == 'break' and r == 1:
                    break
        return lines, False
    at_loop = list(state)
    for r in range(N):
        at_start = state[r]
        t = r if target == 'own' else (r + 1) % N
        # An implementor with a `nocopy` object, changed where the loop
        # reads it: the element of the round under way, or one the copy of
        # an array has still to give (a loop in a lambda over an array is
        # given the whole array by the call).
        if kind == 'nocopy' and layout != 'small' and \
                (t == r or (loop in ('array', 'bvec') and t > r) or loop == 'arraylambda'):
            return lines, True
        state[t] = 10 + r
        if kind == 'iface' and loop not in ARRAYS:
            seen = state[r]             # the element itself (#2327)
        elif loop in ARRAYS:
            seen = at_loop[r]
        else:
            seen = at_start
        lines.append(str(name_len(seen)))
        if exit_ == 'break' and r == 0:
            break
    return lines, False


def cases():
    for kind in KINDS:
        for loop in LOOPS:
            if loop == 'part' and kind != 'vec':
                continue
            # (a list of interface values has no view)
            if kind == 'iface' and loop == 'view':
                continue
            for target in TARGETS:
                for exit_ in EXITS:
                    # the other target and the other exit where the loop
                    # is the plain one of its kind
                    if (target == 'next' or exit_ == 'break') and loop not in ('list', 'array', 'bvec', 'part'):
                        continue
                    if target == 'next' and exit_ == 'break':
                        continue
                    for layout in LAYOUTS:
                        yield (kind, loop, target, exit_, layout)


def run_one(ironc, work, case, expect_unkept):
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(program(*case))
    p = subprocess.run([ironc, 'check', '--borrow-check=off', src], capture_output=True, text=True, timeout=300)
    if p.returncode != 0:
        return tag, 'fail', f'rejected:\n{p.stdout[-600:]}{p.stderr[-600:]}'
    exe = os.path.join(work, tag + '.bin')
    p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600,
                       cwd=work)
    if p.returncode != 0:
        return tag, 'fail', f'does not build:\n{p.stdout[-600:]}{p.stderr[-600:]}'
    p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                        '--errors-for-leak-kinds=definite,indirect', exe],
                       capture_output=True, text=True, timeout=600, cwd=work)
    os.remove(exe)
    want, stops = expected(*case)
    bad = None
    # (a program that stops leaves what it holds: only an access counts)
    if 'Invalid ' in p.stderr or p.returncode == 77 or (not stops and 'definitely lost' in p.stderr):
        bad = 'memory error:\n' + p.stderr[:900]
    elif stops and (p.returncode == 0 or f'iron: {STOP}' not in p.stderr):
        bad = f'exit {p.returncode}, expected to stop with "{STOP}":\n{p.stdout[-300:]}{p.stderr[:600]}'
    elif not stops and p.returncode != 0:
        bad = f'exit {p.returncode}:\n{p.stderr[:900]}'
    elif p.stdout.split('\n')[:-1] != want:
        bad = f'printed {p.stdout.splitlines()} expected {want}'
    if bad is None:
        return tag, 'stop' if stops else 'ok', ''
    return (tag, 'unkept', bad) if expect_unkept else (tag, 'fail', bad)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs, only, expect_unkept, listing = 4, None, False, False
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--expect-unkept':
            expect_unkept = True; i += 1
        elif args[i] == '--list':
            listing = True; i += 1
        else:
            print(f'unknown argument {args[i]}')
            return 2
    todo = [c for c in cases() if not only or only in '_'.join(c)]
    if listing:
        for c in todo:
            print('_'.join(c))
        return 0
    try:
        subprocess.run(['valgrind', '--version'], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        print('for_round_cell_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'unkept': 0, 'fail': 0}
    failed = []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, expect_unkept), todo):
            counts[status] += 1
            if status in ('fail', 'unkept') and len(failed) < 12:
                failed.append((tag, status, detail))
    for tag, status, detail in failed:
        if status == 'fail' or expect_unkept:
            print(f'{status.upper()} {tag}: {detail}')
    summary = (f'{len(todo)} programs: {counts["ok"]} read what the model says in every layout, '
               f'{counts["stop"]} stop where an object declared nocopy is changed')
    if expect_unkept:
        print(f'for_round_cell_matrix with a compiler from before the change: {summary}, '
              f'{counts["unkept"]} with a memory error or another value')
        return 0
    if counts['fail']:
        print(f'FAIL: for_round_cell_matrix: {counts["fail"]} of {summary}')
        return 1
    print(f'for_round_cell_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
