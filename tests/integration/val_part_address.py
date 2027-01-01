#!/usr/bin/env python3
"""The address of a `val` copied from a place, and of a part of it (#4298).

`val h = o` is a copy. A `val` with nothing to drop has no storage of its
own in the generated code, and a pointer made of a part of it (`f(h.t)`), or
of `h` itself where `o` is an optional known not to be null, was the address
of `o`: it read what was assigned to `o` afterwards.

One function for every combination of

  source   what the `val` is copied from: a variable, a field, an optional
           variable, a field behind one, an interface variable, an object
           on the heap; the first two also with no test around them, in the
           first block of the function
  change   what happens to the source: assigned as a whole, a part of it
           assigned, given to a function with a `var` parameter, freed
  use      how the `val` is used: the whole or a part of it given to a
           pointer parameter, bound to a pointer, handed back by a callee,
           two pointers to one part, which are equal,
           through a second `val`, in a lambda, in a loop; and by value
  order    the pointer is made before the change, or after it

all in one program, which prints the number of every cell that reads
anything but the value that was copied.

  val_part_address.py IRONC
"""
import os
import subprocess
import sys
import tempfile

HEAD = '''object P {
    var x: Int
    init(x: Int) { self.x = x }
}
object In {
    var x: Int
    var t: P
    init(i: Int) {
        self.x = i
        self.t = P(i)
    }
}
object Out {
    var x: Int
    var t: In
    init(i: Int) {
        self.x = i
        self.t = In(i)
    }
}
interface S {
    func a() -> Int
}
object D impl S {
    var x: Int
    var t: P
    init(i: Int) {
        self.x = i
        self.t = P(i)
    }
    func a() -> Int { return self.x }
}
object E impl S {
    func a() -> Int { return 0 }
}
func p_p(p: *P) -> Int { return p.x }
func p_in(p: *In) -> Int { return p.x }
func p_d(p: *D) -> Int { return p.x }
func k_p(p: *P) -> *P { return p }
func k_in(p: *In) -> *In { return p }
func k_d(p: *D) -> *D { return p }
func v_p(p: P) -> Int { return p.x }
func v_in(p: In) -> Int { return p.x }
func v_d(p: D) -> Int { return p.x }
func e_p(a: *P, b: *P) -> Int {
    if a == b { return a.x }
    return 0
}
func e_in(a: *In, b: *In) -> Int {
    if a == b { return a.x }
    return 0
}
func e_d(a: *D, b: *D) -> Int {
    if a == b { return a.x }
    return 0
}
func c_var(var o: In) { o = In(9) }
func c_field(var o: Out) { o = Out(9) }
func c_opt(var o: In?) { o = In(9) }
func c_optfield(var o: Out?) { o = Out(9) }
func c_iface(var o: S) { o = D(9) }
'''
# source: (declaration, test, the place copied, its type, changes)
SOURCES = {
    'var': ('var o = In(3)', 'true', 'o', 'In', ['o = In(9)', 'o.x = 9\n        o.t = P(9)', 'o.x = 9\n        o.t.x = 9', 'c_var(o)']),
    'plain': ('var o = In(3)', '', 'o', 'In', ['o = In(9)', 'c_var(o)']),
    'plainfield': ('var o = Out(3)', '', 'o.t', 'In', ['o = Out(9)', 'o.t.x = 9\n        o.t.t.x = 9']),
    'heap': ('var o = heap In(3)', '', 'o', 'In', ['o.x = 9\n        o.t = P(9)\n        free o', 'free o']),
    'field': ('var o = Out(3)', 'true', 'o.t', 'In', ['o = Out(9)', 'o.t = In(9)', 'o.t.x = 9\n        o.t.t.x = 9', 'c_field(o)']),
    'opt': ('var o: In? = In(3)', 'o != null', 'o', 'In', ['o = In(9)', 'o = null', 'c_opt(o)']),
    'optfield': ('var o: Out? = Out(3)', 'o != null', 'o.t', 'In', ['o = Out(9)', 'o = null', 'c_optfield(o)']),
    'iface': ('var o: S = D(3)', 'o is D', 'o', 'D', ['o = D(9)', 'c_iface(o)']),
}
SHORT = {'P': 'p', 'In': 'in', 'D': 'd'}


def uses(typ):
    """(made before or after the change, the number read)"""
    for place, t in (('h', typ), ('h.t', 'P')):
        s = SHORT[t]
        yield '', 'p_%s(%s)' % (s, place)
        yield 'val p: *%s = %s' % (t, place), 'p.x'
        yield 'val p = k_%s(%s)' % (s, place), 'p.x'
        yield 'val p = k_%s(%s)' % (s, place), 'p_%s(p)' % s
        yield 'val f = func() -> Int { return p_%s(%s) }' % (s, place), 'f()'
        yield 'val p: *%s = %s' % (t, place), 'e_%s(p, %s)' % (s, place)
        yield '', 'e_%s(k_%s(%s), %s)' % (s, s, place, place)
        yield '', 'v_%s(%s)' % (s, place)
        yield 'var m = 0\n        for i in range(3) { m += p_%s(%s) }' % (s, place), 'm / 3'
    yield 'val z = h', 'p_p(z.t)'
    yield 'val z = h.t', 'p_p(z)'
    yield '', 'h.x + h.t.x - 3'


def cells():
    for name, (decl, test, place, typ, changes) in SOURCES.items():
        for change in changes:
            for make, read in uses(typ):
                for late in (False, True) if make else (False,):
                    steps = ['val h = ' + place] + ([change, make] if late else [make, change])
                    yield ('%s / %s / %s / %s' % (name, change, make, read)).replace('\n', ';'), \
                        '    %s\n    %s{\n        %s\n        n = %s\n    }\n    return n\n' % (
                            'var n = 0\n    ' + decl, 'if %s ' % test if test else '',
                            '\n        '.join(s for s in steps if s), read)


def main():
    ironc = os.path.abspath(sys.argv[1])
    all_cells = list(cells())
    src = [HEAD]
    for i, (_, body) in enumerate(all_cells):
        src.append('func f%d() -> Int {\n%s}\n' % (i, body))
    src.append('func main() {\n')
    src += ['    println("%d {f%d()}")\n' % (i, i) for i in range(len(all_cells))]
    src.append('}\n')
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, 'cells.iron'), 'w') as f:
            f.write('\n'.join(src))
        bad = 0
        for flags in (['--borrow-check=off'], ['--borrow-check=off', '--no-optimize']):
            p = subprocess.run([ironc, 'build', 'cells.iron', '-o', 'cells'] + flags, cwd=d,
                               capture_output=True, text=True)
            if p.returncode:
                out = p.stdout + p.stderr
                print(out[max(out.find('error'), 0):][:2000])
                return 1
            p = subprocess.run([os.path.join(d, 'cells')], cwd=d, capture_output=True, text=True)
            got = dict(line.split() for line in p.stdout.splitlines())
            for i, (name, _) in enumerate(all_cells):
                if got.get(str(i)) != '3':
                    bad += 1
                    print('FAIL %s: %s, not 3' % (name, got.get(str(i), 'no answer ' + p.stderr[:80])))
    print('val_part_address %s (%d cells)' % ('FAILED' if bad else 'OK', len(all_cells)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
