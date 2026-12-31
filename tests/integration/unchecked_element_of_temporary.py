#!/usr/bin/env python3
"""`fx().get_unchecked(1)` of an array of fixed size or a bounded vector that
is a temporary is the element `fx()[1]` is (#2914): the temporary is kept
until its statement ends, a method runs on the element in it, and all of it
is released once. The method ran on a copy that nothing owned.

A program for each kind of temporary, with a function for each kind of
element and each use of one. The program written with `get_unchecked` prints
what the one written with the subscript prints, and leaves no block and no
invalid access under valgrind (skipped when it is not installed).

  unchecked_element_of_temporary.py IRONC [--keep DIR]
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Res {
    val n: Int
    val s: String
    init(n: Int) {
        self.n = n
        self.s = name(n)
    }
    copy { println("copy {self.n}") }
    drop { println("drop {self.n}") }
}
object Part {
    var items: [String]
    init(i: Int) { self.items = [name(i)] }
    func grow() -> Int {
        self.items.push(name(9))
        return self.items.len()
    }
    readonly func size() -> Int { return self.items.len() }
}
nocopy object Own {
    var items: [String]
    var r: Res
    init(i: Int) {
        self.items = [name(i)]
        self.r = Res(i)
    }
    func grow() -> Int {
        self.items.push(name(9))
        return self.items.len()
    }
    readonly func size() -> Int { return self.items.len() }
}
interface Sized {
    readonly func size() -> Int
    func grow() -> Int
}
object Listed impl Sized {
    var items: [String]
    init(i: Int) { self.items = [name(i)] }
    func grow() -> Int {
        self.items.push(name(9))
        return self.items.len()
    }
    readonly func size() -> Int { return self.items.len() }
}
object Counted impl Sized {
    var n: Int
    init(n: Int) { self.n = n }
    func grow() -> Int {
        self.n += 1
        return self.n
    }
    readonly func size() -> Int { return self.n }
}
func made(i: Int) -> func() -> Int {
    val s = name(i)
    return func() -> Int { return s.len() }
}
'''
METHODS = ('grow', 'grow_twice', 'size', 'if', 'while', 'return', 'statement')
# element: (type, value, what is read of `x: type`, uses)
ELEMENTS = {
    'part': ('Part', 'Part(%d)', 'x.size()', METHODS + ('field', 'argument', 'for_items')),
    'own': ('Own', 'Own(%d)', 'x.size()', METHODS + ('field', 'argument', 'for_items')),
    'interface': ('Sized', 'Listed(%d)', 'x.size()', METHODS + ('argument',)),
    'string': ('String', 'name(%d)', 'x.len()', ('bind', 'argument', 'upper', 'return', 'statement')),
    'list': ('[String]', '[name(%d)]', 'x.len()', ('argument', 'for', 'return', 'statement')),
    'res': ('Res', 'Res(%d)', 'x.n', ('bind', 'argument', 'fields', 'return', 'statement')),
    'function': ('func() -> Int', 'made(%d)', 'x()', ('bind', 'call', 'argument', 'return', 'statement')),
}
USES = {
    'grow': 'println("{@.grow()}")',
    'grow_twice': 'println("{@.grow() + @.grow()}")',
    'size': 'println("{@.size()}")',
    'if': 'if @.size() > 0 { println("yes") }',
    'while': 'var k = 0\n    while @.size() > k { k += 1 }\n    println("{k}")',
    'return': 'println("{back_$()}")',
    'statement': '@',
    'field': 'println("{@.items.len()} {@.items[0]}")',
    'argument': 'println("{use_$(@)}")',
    'for_items': 'for x in @.items { println(x) }',
    'for': 'for x in @ { println(x) }',
    'bind': 'val e = @\n    println("{use_$(e)}")',
    'upper': 'println(@.upper())',
    'fields': 'println("{@.s} {@.n}")',
    'call': 'println("{@()}")',
}
SHAPES = ('fixed', 'bounded', 'field')


def program(shape, at):
    out, calls = [PRELUDE], []
    for kind, (ty, value, read, uses) in ELEMENTS.items():
        array = '[%s; %s]' % (ty, '<=3' if shape == 'bounded' else '2')
        pair = '[%s, %s]' % (value % 1, value % 2)
        if shape == 'field':
            out.append('object Holder_%s {\n    val a: %s\n}' % (kind, array))
            out.append('func mk_%s() -> Holder_%s { return Holder_%s(%s) }' % (kind, kind, kind, pair))
            element = 'mk_%s().a%s' % (kind, at)
        else:
            out.append('func mk_%s() -> %s { return %s }' % (kind, array, pair))
            element = 'mk_%s()%s' % (kind, at)
        out.append('func use_%s(x: %s) -> Int { return %s }' % (kind, ty, read))
        out.append('func back_%s() -> Int { return %s }' % (kind, read.replace('x', element, 1)))
        for use in uses:
            body = USES[use].replace('@', element).replace('$', kind)
            out.append('func %s_%s() {\n    %s\n}' % (kind, use, body))
            calls.append('    println("%s %s")\n    %s_%s()' % (kind, use, kind, use))
    return '\n'.join(out) + '\nfunc main() {\n' + '\n'.join(calls) + '\n    println("end")\n}\n'


def main():
    ironc = str(Path(sys.argv[1]).resolve())
    keep = sys.argv[sys.argv.index('--keep') + 1] if '--keep' in sys.argv else None
    valgrind = shutil.which('valgrind')
    failed = 0

    def fail(what, text):
        nonlocal failed
        failed += 1
        print('FAIL %s\n%s' % (what, text[:2500]))

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(keep or tmp)
        work.mkdir(parents=True, exist_ok=True)
        for shape in SHAPES:
            printed = {}
            for how, at in (('subscript', '[1]'), ('get_unchecked', '.get_unchecked(1)')):
                src = work / ('%s_%s.iron' % (shape, how))
                src.write_text(program(shape, at))
                for mode in ('on', 'off'):
                    name = '%s %s (%s)' % (shape, how, mode)
                    exe = work / ('%s_%s_%s' % (shape, how, mode))
                    r = subprocess.run([ironc, 'build', '--borrow-check=' + mode, str(src), '-o', str(exe)],
                                       capture_output=True, text=True)
                    if r.returncode:
                        fail(name + ': does not build', r.stderr)
                        continue
                    cmd = [str(exe)]
                    if valgrind:
                        cmd = [valgrind, '-q', '--leak-check=full', '--error-exitcode=9',
                               '--errors-for-leak-kinds=definite,indirect'] + cmd
                    r = subprocess.run(cmd, capture_output=True, text=True)
                    if r.returncode or not r.stdout.endswith('end\n'):
                        fail('%s: exit %d' % (name, r.returncode), r.stderr)
                    want = printed.setdefault('text', r.stdout)
                    if r.stdout != want:
                        differ = [a + '  /  ' + b for a, b in zip(want.split('\n'), r.stdout.split('\n'))
                                  if a != b]
                        fail(name + ': prints something else than the subscript', '\n'.join(differ[:8]))
    print('unchecked_element_of_temporary: %d programs, %d failed%s'
          % (len(SHAPES) * 2, failed, '' if valgrind else ' (no valgrind)'))
    return 1 if failed else 0


sys.exit(main())
