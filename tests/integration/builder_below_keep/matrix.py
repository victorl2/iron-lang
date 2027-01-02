#!/usr/bin/env python3
"""A `StringBuilder` below a value that is kept (#3091).

The arm of a type match, the round of a `for` loop and a call keep what
they were given: the buffer of a list, the table of a map and the cell of a
`Box` are pinned. A builder in an element grows without any of those
moving, and nothing held its bytes: a view of them, in the arm or in a
function the value was lent to, was read after the buffer was freed, in a
default build and with the checker on.

This writes one program for every combination of

  route   how the value is reached: the binding of an arm of a type match
          on a global (`arm`), the same with an implementor kept behind a
          pointer (`large`), on an element of a list (`elem`), on the
          variable of a loop (`round`), the variable of a loop over
          objects in a method that runs a stored function value (`rows`; an
          owner no handle holds is refused in every build),
          a list behind a `shared` handle lent
          to a function that runs a stored function value (`handle`)
  shape   where the builder is: an element of a list (`sbs`), of a list in
          a list (`lists`), in a `nocopy` object in a list (`objs`), in a
          list of an object in a list (`objlist`), in an implementor in a
          list of interface values (`ifaces`), in the cell of a `Box`
          (`box`); a field (`field`), which was held before
  mode    the list lent to a function (`call`), a view of the list
          (`view`, lists of objects and of builders), the builder alone lent
          (`lend`), its bytes read in the arm (`read`), the builder lent to
          a method that adds to it in place and writes the room `spare` gave
          it (`spare`, only with `rows`: elsewhere it is E0235 or E0377)
  when    the builder grows between the view and its last read (`under`);
          within its capacity (`within`); after the arm or the call
          (`after`); a builder of another value grows (`other`); before the
          view is made (`before`): the arm, the round and the function read
          the builder where it lies, so that is no stop

and holds a build of each, under valgrind, to this: no memory error;
`under` stops with the panic of a held builder; the others run to their
end and print what they read. A `field` that `rows` lends to a function is
the loop's copy of an object declared `nocopy`: there `under` and `within`
stop with the panic of a changed object. `cells()` says what is not written and why.

An arm that reads its binding after the value was changed inside is refused
in every build (E0377, #2584), as it is for a local variable: `refused()`.
So is a function value that runs under a view of an object named by a copy
of a global handle (#1826). Those programs must be refused, and are then built with `--no-borrow-check`
and held to the same, since the checker does not follow every change (#3844).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
"""
import argparse
import concurrent.futures
import itertools
import os
import shutil
import subprocess
import sys

STOP = 'StringBuilder changed while a for loop is reading the element it is in'
GUARD = 'an object that is in use was changed'
CELL = '''nocopy object Cell {
    var sb: StringBuilder
    init(n: Int) {
        self.sb = StringBuilder()
        self.sb.push_str(name(n))
    }
}
'''
ROW = '''object Row {
    var sbs: [StringBuilder]
    init(n: Int) {
        self.sbs = []
        self.sbs.push(StringBuilder())
        self.sbs[0].push_str(name(n))
    }
}
'''
PART = '''interface Part {
    func grow(n: Int)
    readonly func show() -> String
}
object Text impl Part {
    var sb: StringBuilder
    init(n: Int) {
        self.sb = StringBuilder()
        self.sb.push_str(name(n))
    }
    func grow(n: Int) { self.sb.push_str(name(n)) }
    readonly func show() -> String {
        val b = self.sb.bytes()
        touch(100)
        return b.to_string()
    }
}
object Mark impl Part {
    var n: Int
    init(n: Int) { self.n = n }
    func grow(n: Int) { self.n = n }
    readonly func show() -> String { return "mark" }
}
'''
# shape: declarations, type of the field, how it is made, the builder of `{r}`
SHAPES = {
    'sbs': ('', '[StringBuilder]', ['self.v = []', 'self.v.push(StringBuilder())', 'self.v[0].push_str(name(n))'],
            '{r}[0]'),
    'lists': ('', '[[StringBuilder]]', ['self.v = []', 'self.v.push([])', 'self.v[0].push(StringBuilder())',
                                        'self.v[0][0].push_str(name(n))'], '{r}[0][0]'),
    'objs': (CELL, '[Cell]', ['self.v = []', 'self.v.push(Cell(n))'], '{r}[0].sb'),
    'objlist': (ROW, '[Row]', ['self.v = []', 'self.v.push(Row(n))'], '{r}[0].sbs[0]'),
    'ifaces': (PART, '[Part]', ['self.v = []', 'self.v.push(Mark(1))', 'self.v.push(Text(n))'], None),
    'box': (CELL, 'Box[Cell]', ['self.v = Box(Cell(n))'], '{r}.unwrap().sb'),
    'field': (CELL, 'Cell', ['self.v = Cell(n)'], '{r}.sb'),
}
ROUTES = ['arm', 'large', 'elem', 'round', 'rows', 'handle']
MODES = ['call', 'view', 'lend', 'read', 'spare']
WHENS = ['under', 'within', 'after', 'other', 'before']


def cells():
    for route, shape, mode, when in itertools.product(ROUTES, SHAPES, MODES, WHENS):
        # A view through a `Box` is E0370 where it is taken; the lent
        # builder is read by the function it is lent to.
        if shape == 'box' and mode != 'lend':
            continue
        # An implementor is read by its method, which is stopped by the
        # record of its receiver whatever the capacity (GUARD, #2391).
        if shape == 'ifaces' and (mode != 'call' or when in ('within', 'before') or
                                  route in ('rows', 'handle')):
            continue
        if mode == 'view' and (shape not in ('sbs', 'objs') or route in ('rows', 'handle')):
            continue
        if mode == 'spare' and (route != 'rows' or shape == 'box' or when == 'within'):
            continue
        # The view of the handle's list in the function itself is E0370.
        if route == 'handle' and mode == 'read':
            continue
        # A builder in the bytes of what an arm or a round reads is held for
        # the whole of it, whether a view is alive or not (#2539).
        if when == 'before' and shape == 'field' and route != 'handle':
            continue
        # A builder lent alone in the round of a loop over interface values is
        # held for the call, whatever the callee reads (#3027).
        if when == 'before' and route == 'round' and mode == 'lend' and shape != 'box':
            continue
        yield route, shape, mode, when


def text(n):
    return 'name number %d long enough for the heap' % n


def rows(ty, path, mode, when):
    put = []
    lent = path.format(r='d.v') if mode == 'lend' else 'd.v'
    at = path.format(r='d.v' if mode == 'read' else 'p') if mode != 'lend' else 'p'
    read = ['val b = %s.bytes()', 'self.hook(1)', 'println(b.to_string())']
    if mode == 'spare':
        read = ['val r = p.spare(4000)', 'self.hook(1)', 'r[3999] = 65', 'p.commit(0)',
                'println("%s")' % ('{p.len() > 100}' if when == 'before' else text(1))]
        order = {'before': (1, 0, 2, 3, 4), 'after': (0, 2, 3, 4, 1)}.get(when, range(5))
        put = [read[i] for i in order]
        read = ['']
    elif when == 'before':
        read = ['self.hook(1)', read[0], 'println("{b.len() > 100}")']
    elif when == 'after':
        read = [read[0], read[2], read[1]]
    body = [r % at if '%s' in r else r for r in read]
    # (`after` a call: the function has returned, the round goes on.)
    use = [b for b in body if when != 'after' or 'hook' not in b]
    calls = ['self.use(%s)' % lent] + (['self.hook(1)'] if when == 'after' else [])
    return (['object Desk {', '    var g: [Dot]', '    var other: [Dot]', '    var hook: func(Int) -> Void',
             '    init(f: func(Int) -> Void) {', '        self.g = [Dot(1)]', '        self.other = [Dot(1)]',
             '        self.hook = f', '    }', '    func use(p: %s) {' % ('StringBuilder' if mode == 'lend' else ty)]
            + ['        ' + b for b in (use if mode in ('call', 'lend') else ['self.hook(0)'])]
            + ['    }', '    func put(var p: StringBuilder) {'] + ['        ' + b for b in put]
            + ['    }', '    func run() {']
            + (['        self.put(%s)' % path.format(r='self.g[0].v')] if mode == 'spare' else
               ['        for d in self.g {'] + ['            ' + b for b in (body if mode == 'read' else calls)] +
               ['        }'])
            + ['    }', '}', 'func none(n: Int) {}', 'var desk: shared Desk = shared Desk(none)',
               'func grown(n: Int) { desk.%s[0].retag(n) }' % ('other' if when == 'other' else 'g'),
               'func main() {', '    val d = desk', '    d.hook = grown', '    d.run()', '    println("end")', '}', ''])


def program(route, shape, mode, when):
    decls, ty, make, path = SHAPES[shape]
    grow = 'self.v[1].grow(n)' if shape == 'ifaces' else path.format(r='self.v') + '.push_str(name(n))'
    if when == 'within':
        make = make + [path.format(r='self.v') + '.reserve(4096)']
    pad = range(40 if route == 'large' else 0)
    o = ['func name(i: Int) -> String { return "name number {i} long enough for the heap" }', decls.rstrip(),
         'interface Shape {', '    func retag(n: Int)', '}',
         'object Dot impl Shape {', '    var v: ' + ty] + ['    var z%d: Int' % i for i in pad]
    o += ['    init(n: Int) {'] + ['        self.z%d = 0' % i for i in pad] + ['        ' + m for m in make] + ['    }']
    o += ['    func retag(n: Int) {', '        for k in range(20) { %s }' % grow, '    }', '}',
          'object Slab impl Shape {', '    var n: Int', '    init(n: Int) { self.n = n }',
          '    func retag(n: Int) { self.n = n }', '}']
    many = route in ('elem', 'round')
    for g in () if route == 'rows' else ('g', 'other'):
        o.append('var %s: %s' % (g, 'shared Dot = shared Dot(1)' if route == 'handle'
                                 else '[Shape] = [Dot(1)]' if many else 'Shape = Dot(1)'))
    if route == 'rows':
        return '\n'.join(o + rows(ty, path, mode, when))
    root = ('other' if when == 'other' else 'g') + ('[0]' if many else '')
    o.append('func grown(n: Int) { %s.retag(n) }' % root)
    body = '' if when == 'after' else 'grown(n)'
    if route == 'handle':
        o += ['object Hook {', '    var f: func(Int) -> Void', '    init(f: func(Int) -> Void) { self.f = f }', '}',
              'var hook = Hook(grown)', 'func touch(n: Int) {', '    val f = hook.f', '    ' + body.replace('grown', 'f'), '}']
    else:
        o += ['func touch(n: Int) { %s }' % body]
    if mode == 'call' and shape == 'ifaces':
        o.append('func use(p: [Part]) { println(p[1].show()) }')
    elif mode != 'read':
        at = 'p' if mode == 'lend' else path.format(r='p')
        body = ['val b = %s.bytes()' % at, 'touch(100)', 'println(b.to_string())']
        if when == 'before':
            body = [body[1], body[0], 'println("{b.len() > 100}")']
        o += ['func use(p: %s) {' % ('StringBuilder' if mode == 'lend' else
                                         'View' + ty if mode == 'view' else ty)] + ['    ' + b for b in body] + ['}']
    if mode == 'read':
        act = ['val b = %s.bytes()' % path.format(r='d.v'), 'touch(100)', 'println(b.to_string())']
        if when == 'before':
            act = ['touch(100)', act[0], 'println("{b.len() > 100}")']
    else:
        act = ['use(%s)' % ('d.v' if mode == 'call' else 'd.v.view()' if mode == 'view' else path.format(r='d.v'))]
    o.append('func main() {')
    if route == 'handle':
        o += ['    val d = g'] + ['    ' + a for a in act]
    else:
        ind, subject = '    ', 'g[0]' if route == 'elem' else 'g'
        if route == 'round':
            o.append('    for x in g {')
            ind, subject = '        ', 'x'
        o += [ind + 'match %s {' % subject, ind + '    Dot(d) -> {'] + [ind + '        ' + a for a in act]
        o += [ind + '    }', ind + '    Slab(s) -> {}', ind + '}'] + (['    }'] if route == 'round' else [])
    if when == 'after':
        o.append('    grown(5)')
    return '\n'.join(o + ['    println("end")', '}', ''])


def refused(cell):
    """What the error says, for a program that is refused in every build.

    The arm reads its binding, or lends it to a function that reads it, after the builder grew.

    A builder or bytes taken out of a list are not the binding any more.

    `rows` and `handle` name the object by a copy of a global handle, and a
    function value nothing is known of runs while a view of it is held. That
    is refused in every build, as for the global itself. `within` and `other`
    are right programs all the same (#3145).
    """
    route, shape, mode, when = cell
    if route in ('rows', 'handle'):
        held = when in ('under', 'within', 'other') and shape != 'box' and (shape, mode) != ('field', 'read')
        return 'it runs a function value' if held else None
    if route not in ('arm', 'large', 'elem') or when not in ('under', 'within', 'before'):
        return None
    if mode == 'call' or (mode == 'read' and when == 'before') or (mode == 'lend' and shape == 'field'):
        return 'as it was matched'
    return None


def run_cell(ironc, work, cell):
    name = '_'.join(cell)
    src = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.out')
    with open(src, 'w') as f:
        f.write(program(*cell))
    mode = '--borrow-check=off'
    says = refused(cell)
    if says:
        c = subprocess.run([ironc, 'check', mode, src], cwd=work, capture_output=True, text=True, timeout=300)
        if c.returncode == 0 or 'E0377' not in c.stderr + c.stdout or says not in c.stderr + c.stdout:
            return name + ': is not refused with E0377: ' + (c.stderr + c.stdout)[:400]
        mode = '--no-borrow-check'
    b = subprocess.run([ironc, 'build', mode, src, '-o', exe], cwd=work, capture_output=True, text=True, timeout=300)
    if b.returncode != 0:
        return name + ': does not build: ' + (b.stderr + b.stdout)[:400]
    r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', exe], cwd=work, capture_output=True, text=True,
                       timeout=600)
    for left in (exe, src):
        os.remove(left)
    if 'Invalid' in r.stderr or 'uninitialised' in r.stderr or r.returncode == 77:
        return name + ': memory error: ' + r.stderr[:300]
    # The function has the loop's copy of an object declared nocopy: any change
    # of the object in the list stops, also within the capacity (#3106).
    copy = cell[:2] == ('rows', 'field') and cell[2] in ('call', 'lend')
    if cell[3] == 'under' or copy and cell[3] == 'within':
        if (GUARD if cell[1] == 'ifaces' or copy else STOP) not in r.stderr or 'end' in r.stdout:
            return '%s: did not stop (rc %d): %s' % (name, r.returncode, r.stderr[:200])
    elif r.returncode != 0 or r.stdout != ('true' if cell[3] == 'before' else
                                           'name number 1 long enough for the heap') + '\nend\n':
        return '%s: rc %d, printed %r: %s' % (name, r.returncode, r.stdout[:200], r.stderr[:200])
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=2)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only', default='')
    a = ap.parse_args()
    todo = [c for c in cells() if a.only in '_'.join(c)]
    if a.list:
        print('\n'.join('_'.join(c) for c in todo))
        return 0
    if not shutil.which('valgrind'):
        print('builder_below_keep_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(a.work, exist_ok=True)
    os.environ.setdefault('IRON_OFFLINE', '1')
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        bad = [r for r in pool.map(lambda c: run_cell(os.path.abspath(a.ironc), os.path.abspath(a.work), c), todo) if r]
    for r in bad:
        print('FAIL ' + r)
    print('%d programs, %d refused and built without the checker, %d failed' %
          (len(todo), sum(1 for c in todo if refused(c)), len(bad)))
    if bad or not todo:
        return 1
    print('builder_below_keep_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
