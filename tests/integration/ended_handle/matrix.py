#!/usr/bin/env python3
"""A `drop` block that runs at the end of the program uses a `shared` handle
that ended before it (#2831).

The globals end the last declared first, so the block of `late` runs when
the place P, declared after it, has ended. Before, P was null there and the
program crashed without a message. One run for every combination of

  object  what the handle names: `plain` owns nothing, `owning` a string and
          a list, `coded` has a part with a `drop` block of its own, `nested`
          holds a second handle
  place   P: a global, a field of a global object, of an object behind a
          handle, an element of an array of fixed size, an optional, a part
          of a tuple, a payload of an enum
  share   `last` (P was the only handle: the object has ended, and is read
          empty) or `held` (`keep`, declared before `late`, holds it too: the
          object is as it was)
  use     what the block does: reads it, calls a method, binds it, changes
          it, stores it in a list that lives on, makes a weak handle of it,
          assigns P (`assign`: once, `again`: twice, `init`: in the
          init of an object it makes)

The output of each is compared with what MODEL says, under valgrind: no
memory error, and every `drop` block runs once.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--shard K/N]
"""
import os
import re
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

LONG = 'long enough for the heap'
PRELUDE = '''func text(i: Int) -> String { return "name {i} %s" }
object Part { var k: Int
    var s: String
    init(k: Int) { self.k = k
        self.s = text(k) }
    drop { println("part {self.k}") } }
object Leaf { var k: Int
    var s: String
    init(k: Int) { self.k = k
        self.s = text(k) } }
''' % LONG

# object -> its fields, and what fills them
OBJECTS = {
    'plain': ('    var n: Int\n    var m: Int\n', 'self.n = n\n        self.m = 1', '{self.n} {self.m}'),
    'owning': ('    var n: Int\n    var s: String\n    var xs: [String]\n',
               'self.n = n\n        self.s = text(n)\n        self.xs = [text(1), text(2)]',
               '{self.n} [{self.s}] {self.xs.len()}'),
    'coded': ('    var n: Int\n    var s: String\n    var p: Part\n',
              'self.n = n\n        self.s = text(n)\n        self.p = Part(n)',
              '{self.n} [{self.s}] {self.p.k} [{self.p.s}]'),
    'nested': ('    var n: Int\n    var s: String\n    var leaf: shared Leaf\n',
               'self.n = n\n        self.s = text(n)\n        self.leaf = shared Leaf(n)',
               '{self.n} [{self.s}] {self.leaf.k} [{self.leaf.s}]'),
}


def shows(obj, n, ended):
    """What tell() gives for an object made with `n`."""
    if obj == 'plain':          # it owns nothing: nothing of it ends
        return '%d 1' % n
    k, s = (0, '') if ended else (n, 'name %d %s' % (n, LONG))
    if obj == 'owning':
        return '%d [%s] %d' % (k, s, 0 if ended else 2)
    return '%d [%s] %d [%s]' % (k, s, k, s)


# place -> declarations, the global with X as the handle, P, and P assigned X
PLACES = {
    'global': ('', 'var o: shared C = X', 'o', 'o = X'),
    'field': ('object W { var a: String\n    var o: shared C\n    var b: String\n'
              '    init(o: shared C) { self.a = text(8)\n        self.o = o\n        self.b = text(9) } }\n',
              'var w = W(X)', 'w.o', 'w.o = X'),
    'behind': ('object W { var a: String\n    var o: shared C\n    var b: String\n'
               '    init(o: shared C) { self.a = text(8)\n        self.o = o\n        self.b = text(9) } }\n',
               'var w = shared W(X)', 'w.o', 'w.o = X'),
    'fixed': ('', 'var fs: [shared C; 2] = [X, shared C(3)]', 'fs[0]', 'fs[0] = X'),
    'optional': ('', 'var opt: shared C? = X', None, 'opt = X'),
    'tuple': ('', 'var t: (String, shared C) = (text(8), X)', None, 't = (text(8), X)'),
    'enum': ('enum E {\n    None,\n    Some(String, shared C)\n}\n', 'var e = E.Some(text(8), X)', None,
             'e = E.Some(text(8), X)'),
}
# where P has no name of its own: `body` with `h` as the handle
OPENS = {
    'optional': 'val h = opt\n    if h != null { BODY }',
    'tuple': 'val (_, h) = t\n    BODY',
    'enum': 'match e {\n        E.Some(_, h) -> { BODY }\n        E.None -> { println("none") } }',
}
USES = ('read', 'method', 'bind', 'write', 'store', 'weak', 'assign', 'again', 'init')


def program(obj, place, share):
    """The source; line N of its input picks use number N - 1 by its length."""
    fields, fill, tell = OBJECTS[obj]
    decl, var, p, assign = PLACES[place]
    x = 'first()' if share == 'held' else 'shared C(7)'
    src = 'import io\n' + PRELUDE + 'object C {\n%s    init(n: Int) { %s }\n' % (fields, fill)
    src += '    readonly func tell() -> String { return "%s" }\n    func put(n: Int) { self.n = n } }\n' % tell
    src += decl
    src += 'object Late { var k: Int\n    init() { self.k = 1 }\n    drop { act() } }\n'
    src += 'var kept: [shared C] = []\n'
    if share == 'held':
        src += ('object Check { var k: Int\n    init() { self.k = 1 }\n'
                '    drop { println("keeps {keep[0].tell()}") } }\n')
        src += 'var keep: [shared C] = [shared C(7)]\nfunc first() -> shared C { return keep[0] }\nvar check = Check()\n'
    src += 'var late = Late()\n' + var.replace('X', x) + '\n'

    def on(body):
        return OPENS[place].replace('BODY', body) if p is None else body.replace('h.', p + '.').replace('(h)', '(%s)' % p)
    show = on('println("sees {h.tell()}")')
    bodies = {'read': on('println("sees {h.n}")'),
            'method': show,
            'bind': on('val b = (h)\n    val c = b\n    println("sees {c.tell()} {b.n}")'),
            'write': on('h.put(5)\n    println("sees {h.n}")'),
            'store': on('kept.push((h))\n    println("sees {kept[0].tell()}")'),
            'weak': on('val z = (h).weak()\n    val up = z.shared()\n    println("sees {up != null}")'),
            'assign': assign.replace('X', 'shared C(4)') + '\n    ' + show,
            'again': assign.replace('X', 'shared C(4)') + '\n    ' + assign.replace('X', 'shared C(6)') + '\n    ' + show,
            'init': 'val z = Init()\n    ' + show,
            }
    src += 'object Init { var k: Int\n    init() { self.k = 1\n        %s } }\n' % assign.replace('X', 'shared C(4)')
    for use in USES:
        src += 'func act_%s() {\n    %s\n}\n' % (use, bodies[use])
    src += 'var use = 0\nfunc act() {\n'
    for i, use in enumerate(USES):
        src += '    if use == %d { act_%s() }\n' % (i, use)
    src += '}\nfunc main() {\n    val line = IO.read_line()\n    if line != null { use = line.len() }\n    println("end")\n}\n'
    return src


def model(obj, place, share, use):
    """What the program prints."""

    ended = share == 'last'
    n = 7 if obj == 'plain' or not ended else 0
    out = ['end']
    part = ['part 7'] if obj == 'coded' else []
    if ended:
        out += part
    if place == 'fixed' and obj == 'coded':
        out.append('part 3')
    if use == 'read':
        out.append('sees %d' % n)
    elif use in ('method', 'store'):
        out.append('sees ' + shows(obj, 7, ended))
    elif use == 'bind':
        out.append('sees %s %d' % (shows(obj, 7, ended), n))
    elif use == 'write':
        out.append('sees 5')
    elif use == 'weak':
        out.append('sees ' + ('false' if ended else 'true'))
    elif obj == 'coded' and not (use == 'init' and place in ('field', 'behind')):
        # its `drop` block would never run (an assignment of a field inside an
        # init releases nothing and does not ask, #1758)
        return '\n'.join(out) + '\nstops: value assigned while it was ending'
    else:
        out.append('sees ' + shows(obj, 6 if use == 'again' else 4, False))
    if not ended:       # `keep` was the last to hold it, and it is whole
        if use == 'write':
            out.append('keeps ' + shows(obj, 7, False).replace('7', '5', 1))
        else:
            out.append('keeps ' + shows(obj, 7, False))
        out += part
    return '\n'.join(out)


def programs():
    for obj in OBJECTS:
        for place in PLACES:
            for share in ('last', 'held'):
                yield '-'.join((obj, place, share)), (obj, place, share)


def run_one(args):
    ironc, work, name, cell = args
    with open(os.path.join(work, name + '.iron'), 'w') as f:
        f.write(program(*cell))
    try:
        b = subprocess.run([ironc, 'build', name + '.iron', '-o', name + '.bin'], cwd=work,
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return [(name, 'timeout', '')]
    if b.returncode != 0:
        return [(name, 'build', (b.stdout + b.stderr)[-900:])]
    binp = os.path.join(work, name + '.bin')
    results = [(name + '-' + use,) + run_use(binp, i, model(*cell, use)) for i, use in enumerate(USES)]
    os.remove(binp)
    return results


def run_use(binp, use, want):
    try:
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', binp], input='x' * use + '\n',
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', ''
    if re.search(r'^==\d+== (Invalid|Conditional|Use of|Jump|Syscall|Mismatched|Stack)', r.stderr, re.M):
        return 'memory', r.stderr[:900]
    got = r.stdout.strip()
    stop = re.search(r'value assigned while it was ending', r.stderr)
    if r.returncode in (134, -6) and stop:
        got += '\nstops: ' + stop.group(0)
    elif r.returncode != 0:
        return 'exit %d' % r.returncode, r.stdout + r.stderr[:700]
    if got != want:
        return 'output', 'expected\n%s\ngot\n%s' % (want, got)
    return 'stops' if stop else 'runs', ''


def main():
    flags = {'-j': '4', '--only': '', '--shard': '0/1'}
    pos = []
    argv = iter(sys.argv[1:])
    for a in argv:
        if a in flags:
            flags[a] = next(argv)
        else:
            pos.append(a)
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('ended_handle_matrix SKIPPED (no valgrind)')
        return 0
    k, n = map(int, flags['--shard'].split('/'))
    progs = [p for p in programs() if flags['--only'] in p[0]][k::n]
    with ThreadPoolExecutor(int(flags['-j'])) as ex:
        results = [r for rs in ex.map(run_one, [(ironc, work) + p for p in progs]) for r in rs]
    bad = [r for r in results if r[1] not in ('runs', 'stops')]
    for name, outcome, detail in bad:
        print('FAIL %s: %s\n%s' % (name, outcome, detail))
    print('ended_handle_matrix: %d runs, %s' % (
        len(results), ', '.join('%d %s' % (v, c) for c, v in sorted(Counter(r[1] for r in results).items()))))
    print('ended_handle_matrix ' + ('FAILED (%d)' % len(bad) if bad or not results else 'OK'))
    return 1 if bad or not results else 0


if __name__ == '__main__':
    sys.exit(main())
