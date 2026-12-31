#!/usr/bin/env python3
"""What `shared V` and `heap V` keep in their cell ends with the cell (#3045,
#3370): the last handle, or `free`, ends the value, for every kind of value
that owns something. A function value lost its environment and a `Box` its
value, the `drop` block included.

One program for each kind, with a function for each way a cell is made and
ended. It must print one `drop` line for each value a function made, before
the line that ends the function, and leave no block and no invalid access
under valgrind (skipped when it is not installed).

  cell_value_ends.py IRONC [--keep DIR]
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PRELUDE = '''object Res {
    val n: Int
    val text: String
    init(n: Int) {
        self.n = n
        self.text = "the text of a value on the heap, number {n}"
    }
    drop { println("drop {self.n}") }
}
func made(n: Int) -> func() -> Int {
    val r = shared Res(n)
    return func() -> Int { return r.n }
}
enum Job { Run(func() -> Int), Idle }
object Runs { val f: func() -> Int }
object Keeps { val b: Box[Res] }
interface Go { func go() -> Int }
object Goes impl Go {
    val f: func() -> Int
    func go() -> Int { return self.f() }
}
func going() -> Go { return Goes(made(1)) }
func plain() -> Int { return 3 }
'''

# kind: (value, `drop` lines of one value, whether a binding of it is copied)
KINDS = {
    'function': ('made(1)', 1, True),
    'plain_function': ('plain', 0, True),
    'box': ('Box(Res(1))', 1, False),
    'box_of_int': ('Box(3)', 0, False),
    'box_of_box': ('Box(Box(Res(1)))', 1, False),
    'box_of_function': ('Box(made(1))', 1, False),
    'object_with_function': ('Runs(made(1))', 1, True),
    'object_with_box': ('Keeps(Box(Res(1)))', 1, False),
    'list_of_functions': ('[made(1), made(2)]', 2, False),
    'list_of_boxes': ('[Box(Res(1)), Box(Res(2))]', 2, False),
    'enum_with_function': ('Job.Run(made(1))', 1, True),
    'interface': ('going()', 1, False),
    'string': ('"a text of {3} words that lies on the heap"', 0, True),
    'mutex': ('Mutex(Res(1))', 1, False),
    'mutex_of_box': ('Mutex(Box(Res(1)))', 1, False),
    'mutex_of_function': ('Mutex(made(1))', 1, False),
    'rwlock': ('RWLock(Res(1))', 1, False),
    'channel': ('Channel[Res](3)', 0, False),
}
# way: (body, values made, needs a value that a binding of is copied)
WAYS = {
    'shared': ('val a = shared @', 1, False),
    'shared_twice': ('val a = shared @\n    val b = a', 1, False),
    'shared_replaced': ('var a = shared @\n    a = shared @', 2, False),
    'shared_in_list': ('val a = [shared @, shared @]', 2, False),
    'shared_in_lock': ('val a = Mutex(shared @)', 1, False),
    'shared_in_loop': ('for i in range(3) {\n        val a = shared @\n'
                       '        if i == 1 { continue }\n    }', 3, False),
    'shared_in_task': ('val a = shared @\n    val t = spawn("t") {\n        val b = a\n'
                       '        return 1\n    }\n    val r = await t\n    println("{r}")', 1, False),
    'shared_of_binding': ('val v = @\n    val a = shared v\n    val b = shared v', 1, True),
    'heap': ('val a = heap @\n    free a', 1, False),
    'heap_deferred': ('val a = heap @\n    defer free a', 1, False),
    'heap_replaced': ('var a = heap @\n    a = @\n    free a', 2, False),
    'heap_in_loop': ('for i in range(3) {\n        val a = heap @\n        defer free a\n'
                     '        if i == 1 { continue }\n    }', 3, False),
    'heap_of_binding': ('val v = @\n    val a = heap v\n    free a', 1, True),
}
# A `Box` that was given back by hand is empty when its cell ends. (The
# checker takes `free` after it for a second one.)
FREED = '''//iron:noborrow
func way_box_freed() {
    val a = heap Box(Res(1))
    a.free()
    println("{a.is_null()}")
    free a
    val b = shared Box(Res(2))
    b.free()
    println("{b.is_null()}")
}
'''


def program(kind):
    value, drops, copied = KINDS[kind]
    out, calls, want = [PRELUDE], [], {}
    for way, (body, count, binding) in WAYS.items():
        if binding and not copied:
            continue
        out.append('func way_%s() {\n    %s\n}\n' % (way, body.replace('@', value)))
        want[way] = count * drops
    if kind == 'box':
        out.append(FREED)
        want['box_freed'] = 2
    # An object that can be copied has a `drop` block of its own copy; the
    # values here share the `Res` they capture, so each ends once.
    for way in want:
        calls.append('    way_%s()\n    println("end %s")' % (way, way))
    return '\n'.join(out) + 'func main() {\n' + '\n'.join(calls) + '\n}\n', want


def main():
    ironc = str(Path(sys.argv[1]).resolve())
    keep = sys.argv[sys.argv.index('--keep') + 1] if '--keep' in sys.argv else None
    valgrind = shutil.which('valgrind')
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(keep or tmp)
        work.mkdir(parents=True, exist_ok=True)
        for kind in KINDS:
            text, want = program(kind)
            src = work / (kind + '.iron')
            src.write_text(text)
            for mode in ('on', 'off'):
                exe = work / (kind + '_' + mode)
                r = subprocess.run([ironc, 'build', '--borrow-check=' + mode, str(src), '-o', str(exe)],
                                   capture_output=True, text=True)
                if r.returncode:
                    print('FAIL %s (%s): does not build\n%s' % (kind, mode, r.stderr[:1500]))
                    failed += 1
                    continue
                cmd = [str(exe)]
                if valgrind:
                    cmd = [valgrind, '-q', '--leak-check=full', '--error-exitcode=9',
                           '--errors-for-leak-kinds=definite,indirect'] + cmd
                r = subprocess.run(cmd, capture_output=True, text=True)
                if r.returncode:
                    print('FAIL %s (%s): exit %d\n%s' % (kind, mode, r.returncode, r.stderr[:1500]))
                    failed += 1
                drops, got = 0, {}
                for line in r.stdout.split('\n'):
                    if line.startswith('drop '):
                        drops += 1
                    elif line.startswith('end '):
                        got[line[4:]], drops = drops, 0
                if got != want:
                    diff = {w: (got.get(w), want[w]) for w in want if got.get(w) != want[w]}
                    print('FAIL %s (%s): `drop` blocks run and expected: %s' % (kind, mode, diff))
                    failed += 1
    print('cell_value_ends: %d kinds, %d failed%s'
          % (len(KINDS), failed, '' if valgrind else ' (no valgrind)'))
    return 1 if failed else 0


sys.exit(main())
