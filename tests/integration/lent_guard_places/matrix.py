#!/usr/bin/env python3
"""The places a value lent by value is guarded in (#2390, #2580).

An operation that is lent a value reads the bytes it was given. A part of
the value whose release runs code or gives a resource back (an object with
a `drop` block, a `nocopy` object, a lock) is kept by nothing: replacing it
where the value lies while the operation runs would let the operation read
the part after its `drop` block ran. The bytes the value lies in are
guarded for the operation instead, and the program stops before the block
runs. #2390 did that for a place with one address the lowering names; this
matrix is over every way of reaching the value, the ones of #2580 among
them: a value bound with `heap` or in an arena, an element of a list laid
out in columns, what `get` lends at a computed index, the object behind a
`shared` handle or a pointer when it is the receiver itself, an element
read through a view, an element of a local list changed through a writable
view of it, a field read through a pointer or a handle a call returns.

It writes one program for every combination that makes sense of

  kind     the part nothing keeps: an object with a `drop` block; one that
           owns a String as well; a `nocopy` object; a `nocopy` object with
           a `drop` block that owns a list; a lock; an object with a
           `drop` block in a value that owns a list of its own (the value
           is kept by what it owns and guarded beside it)
  place    where the value lies and how the operand reaches it (PLACES)
  op       the value is an argument (`arg`), the receiver of a method that
           does not change it (`method`), or the part itself is the
           argument (`part`)
  change   what a function value the operation runs does before the
           operation reads the value: nothing (`none`), replaces the part
           (`part`), replaces the whole value (`whole`), replaces the part
           of another value of the same kind (`other`), grows the list the
           value is an element of (`grow`), ends every element of that
           list (`clear`), assigns the list (`assign`), replaces the
           handle the receiver was read from (`handle`: the object lives
           on for the call)

and requires of a default build of every program `ironc check` accepts

  - no invalid read or write under valgrind;
  - the operation never reads a part after its `drop` block ran, and no
    block runs twice for one part (the block prints `drop N` and the tick
    of a clock it advances; what the operation read is printed with its N
    and the tick it read);
  - `none`, `other` and `handle` run to the end and the operation reads
    the value it was lent;
  - `part` and `whole` stop with the runtime's message, or the operation
    reads the new part (a value that is lent where it lies);
  - `clear` and `assign` stop;
  - `grow` runs or stops, and where the value is the object behind a
    handle that is an element of the list and is the receiver, `grow`,
    `clear` and `assign` run to the end (the list is not what is lent,
    and the handle is kept for the call);
  - the cells of held() still end as they did: the open issue each waits
    for is named there.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--open-kinds] [--build-flag FLAG]...

The fixtures of released/ are run with the matrix, whatever the stride:
one written program per place of #2580 that must stop in a default and a
release build before any `drop` block runs.

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the guard of an operand changes). --expect-open
is for a compiler from before #2580: a program that reads a dropped part
or freed memory, or does not stop, is counted and is no failure.
--verdicts prints how each program ends. --open-kinds runs the cells of
the kinds of OPEN_KINDS as well, whatever way they end.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BUILD_FLAGS = []
OPEN_ALL = False

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var clock: Int = 0
func tick() -> Int {
    clock += 1
    return clock
}
'''

# kind: (declaration of Res, extra fields of Holder, their initialisers,
#        what the reader prints of a Res `%s`, has a drop block or a lock)
KINDS = {
    'drop': ('''object Res {
    var n: Int
    init(i: Int) { self.n = i }
    drop { println("drop {self.n} at {tick()}") }
}
''', '', '', '{%s.n} at {clock}', True),
    'drop_string': ('''object Res {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
    drop { println("drop {self.n} at {tick()}") }
}
''', '', '', '{%s.n} at {clock} {%s.s}', True),
    'nocopy': ('''nocopy object Res {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
}
''', '', '', '{%s.n} at {clock} {%s.s}', False),
    'nocopy_list': ('''nocopy object Res {
    var s: String
    var xs: [String]
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.xs = [name(i)]
        self.n = i
    }
    drop { println("drop {self.n} at {tick()}") }
}
''', '', '', '{%s.n} at {clock} {%s.s} {%s.xs[0]}', True),
    'lock': ('''object Res {
    var m: Mutex[Int]
    var n: Int
    init(i: Int) {
        self.m = Mutex(i)
        self.n = i
    }
}
''', '', '', '{%s.n} at {clock} {%s.m.lock().get()}', True),
    'drop_in_owner': ('''object Res {
    var n: Int
    init(i: Int) { self.n = i }
    drop { println("drop {self.n} at {tick()}") }
}
''', '    var log: [String]\n', '        self.log = [name(i)]\n', '{%s.n} at {clock}', True),
}


def declarations(kind):
    res, fields, inits, reader, _ = KINDS[kind]
    r = reader.replace('%s', 'self.r')
    h = reader.replace('%s', 'h.r')
    p = reader.replace('%s', 'r')
    return HEAD + res + '''object Holder {
    var r: Res
%s    var k: Int
    init(i: Int) {
        self.r = Res(i)
%s        self.k = i
    }
    readonly func peek(f: func() -> Void) -> String {
        f()
        return "%s"
    }
}
func read(h: Holder, f: func() -> Void) -> String {
    f()
    return "%s"
}
func readr(r: Res, f: func() -> Void) -> String {
    f()
    return "%s"
}
''' % (fields, inits, r, h, p)


# place: globals, statements of main before the call, the operand as a
# Holder (None when the place can only be a receiver), the receiver of
# `peek`, the Holder to write through in the function value, the one of
# another value, how the list grows (or None), whether the function value
# is a closure of main (the place is a local) or a function of the
# program, the n of the value that is lent, the list the value is an
# element of (or None), whether the value is an object behind a handle
# that is the element (a change of the list releases nothing of it).
def place(globs='', setup='', value=None, recv=None, write=None, other=None, grow=None,
          local=False, n=1, whole=True, wrap=None, handle=None, lst=None, behind=False):
    return dict(globs=globs, setup=setup, value=value, recv=recv if recv else value,
                write=write, other=other, grow=grow, local=local, n=n, whole=whole, wrap=wrap,
                handle=handle, lst=lst if lst else 'hs' if grow else None, behind=behind)


LIST = 'var hs: [Holder] = []\n'
SOA = 'var hs: [Holder, layout: soa] = []\n'
PUSH2 = 'hs.push(Holder(1))\n    hs.push(Holder(2))\n'
# past the capacity of the list: its buffer moves
GROW = 'for k in range(20) { hs.push(Holder(30 + k)) }'
SH = ('object SH {\n    var h: shared Holder\n    var k: Int\n'
      '    init(i: Int) {\n        self.h = shared Holder(i)\n        self.k = i\n    }\n}\n')
SHARED = 'var gn: shared Holder = shared Holder(1)\nvar gm: shared Holder = shared Holder(2)\n'

PLACES = {
    # The places #2390 guards: these ended as they do now before #2580.
    'global': place('var g: Holder = Holder(1)\nvar g2: Holder = Holder(2)\n', '', 'g',
                    write='g', other='g2'),
    'elem': place(LIST, PUSH2, 'hs[1]', write='hs[1]', other='hs[0]',
                  grow=GROW, n=2),
    'get': place(LIST, PUSH2, 'hs.get(1)', write='hs[1]', other='hs[0]',
                 grow=GROW, n=2),
    'field_behind_handle': place(
        'object Outer {\n    var h: Holder\n    init(i: Int) { self.h = Holder(i) }\n}\n'
        'var go: shared Outer = shared Outer(1)\nvar go2: shared Outer = shared Outer(2)\n',
        '', 'go.h', write='go.h', other='go2.h'),
    # A value bound with `heap`, and one in an arena.
    'heap': place('', 'var h = heap Holder(1)\n    defer free h\n'
                  '    var h2 = heap Holder(2)\n    defer free h2\n', 'h',
                  write='h', other='h2', local=True, whole=False),
    'arena': place('', 'val arena = Arena(4096)\n'
                   '    var h = heap(in: arena, allow_drop_skip: true) Holder(1)\n'
                   '    var h2 = heap(in: arena, allow_drop_skip: true) Holder(2)\n', 'h',
                   write='h', other='h2', local=True, whole=False),
    # An element of a list laid out in columns.
    'soa_elem': place(SOA, PUSH2, 'hs[1]', write='hs[1]', other='hs[0]',
                      grow=GROW, n=2),
    'soa_get': place(SOA, PUSH2, 'hs.get(1)', write='hs[1]', other='hs[0]',
                     grow=GROW, n=2),
    'soa_computed': place(SOA, PUSH2 + '    val i = 0\n', 'hs[i + 1]', write='hs[1]',
                          other='hs[0]', grow=GROW, n=2),
    'soa_get_computed': place(SOA, PUSH2 + '    val i = 0\n', 'hs.get(i + 1)', write='hs[1]',
                              other='hs[0]', grow=GROW, n=2),
    'soa_local': place('', 'var hs: [Holder, layout: soa] = []\n    ' + PUSH2, 'hs[1]',
                       write='hs[1]', other='hs[0]', grow=GROW, local=True, n=2),
    # A list in rows of an object another list of the program lays out in
    # columns: the generated list type is the one that may have columns.
    'rows_beside_soa': place(LIST + 'var cs: [Holder, layout: soa] = []\n',
                             PUSH2 + '    cs.push(Holder(5))\n', 'hs[1]', write='hs[1]',
                             other='hs[0]', grow=GROW, n=2),
    # What `get` lends at a computed index.
    'get_computed': place(LIST, PUSH2 + '    val i = 0\n', 'hs.get(i + 1)', write='hs[1]',
                          other='hs[0]', grow=GROW, n=2),
    'elem_computed': place(LIST, PUSH2 + '    val i = 0\n', 'hs[i + 1]', write='hs[1]',
                           other='hs[0]', grow=GROW, n=2),
    # The object behind a `shared` handle or a pointer, as the receiver.
    'shared_global': place(SHARED, '', None, 'gn', write='gn', other='gm', whole=False,
                           handle='gn = shared Holder(9)'),
    'shared_local': place('', 'val ln = shared Holder(1)\n    val lm = shared Holder(2)\n',
                          None, 'ln', write='ln', other='lm', local=True, whole=False),
    'shared_field': place(
        'object Outer {\n    var h: shared Holder\n    init(i: Int) { self.h = shared Holder(i) }\n}\n'
        'var go: Outer = Outer(1)\nvar go2: Outer = Outer(2)\n',
        '', None, 'go.h', write='go.h', other='go2.h', whole=False,
        handle='go.h = shared Holder(9)'),
    'shared_elem': place('var ns: [shared Holder] = []\n',
                         'ns.push(shared Holder(1))\n    ns.push(shared Holder(2))\n',
                         None, 'ns[0]', write='ns[0]', other='ns[1]', whole=False,
                         handle='ns[0] = shared Holder(9)',
                         grow='for k in range(20) { ns.push(shared Holder(30 + k)) }',
                         lst='ns', behind=True),
    # A handle that is a field of an element, in rows and in columns: the
    # object lies in no list.
    'shared_in_elem': place(
        SH + 'var shs: [SH] = []\n', 'shs.push(SH(1))\n    shs.push(SH(2))\n',
        None, 'shs[1].h', write='shs[1].h', other='shs[0].h', whole=False, n=2,
        handle='shs[1].h = shared Holder(9)',
        grow='for k in range(20) { shs.push(SH(30 + k)) }', lst='shs', behind=True),
    'shared_in_soa_elem': place(
        SH + 'var shs: [SH, layout: soa] = []\n', 'shs.push(SH(1))\n    shs.push(SH(2))\n',
        None, 'shs[1].h', write='shs[1].h', other='shs[0].h', whole=False, n=2,
        handle='shs[1].h = shared Holder(9)',
        grow='for k in range(20) { shs.push(SH(30 + k)) }', lst='shs', behind=True),
    'shared_param': place(SHARED, '', None, 'p', write='gn', other='gm', whole=False,
                          wrap=('shared Holder', 'gn'), handle='gn = shared Holder(9)'),
    'shared_call': place(SHARED + 'func geth() -> shared Holder { return gn }\n', '', None,
                         'geth()', write='gn', other='gm', whole=False,
                         handle='gn = shared Holder(9)'),
    # A handle nothing else holds: the object is dropped when the call
    # has ended, which is no release under the method.
    'shared_temp': place('func fresh() -> shared Holder { return shared Holder(7) }\n' + SHARED,
                         '', None, 'fresh()', write=None, other='gm', whole=False, n=7),
    'pointer_local': place('var g: Holder = Holder(1)\nvar g2: Holder = Holder(2)\n',
                           'val p: *Holder = g\n', None, 'p', write='g', other='g2'),
    'pointer_param': place('var g: Holder = Holder(1)\nvar g2: Holder = Holder(2)\n',
                           '', None, 'p', write='g', other='g2', wrap=('*Holder', 'g')),
    # A field read through a pointer or a handle a call returns.
    'pointer_call': place('var g: Holder = Holder(1)\nvar g2: Holder = Holder(2)\n'
                          'func getp() -> *Holder { return g }\n', '', None, 'getp()',
                          write='g', other='g2'),
    # An element read through a view.
    'view_local': place(LIST, PUSH2 + '    val v = hs.view()\n', 'v[1]', write='hs[1]',
                        other='hs[0]', n=2),
    'view_temp': place(LIST, PUSH2, 'hs.view()[1]', write='hs[1]', other='hs[0]', n=2),
    'view_param': place(LIST, PUSH2, 'p[1]', write='hs[1]', other='hs[0]', n=2,
                        wrap=('View[Holder]', 'hs.view()')),
    'view_mut_local': place(LIST, PUSH2 + '    var v = hs.view_mut()\n', 'v[1]', write='hs[1]',
                            other='hs[0]', n=2),
    # An element of a local list that a writable view of it changes (the
    # place is one the function value reaches since #2426).
    'local_under_view': place('', 'var xs: [Holder] = []\n    xs.push(Holder(1))\n'
                              '    xs.push(Holder(2))\n    var v = xs.view_mut()\n', 'xs[1]',
                              write='v[1]', other='v[0]', local=True, n=2),
    'local_object_under_view': place(
        'object Rack {\n    var xs: [Holder]\n    init() { self.xs = [] }\n}\n',
        'var rack = Rack()\n    rack.xs.push(Holder(1))\n    rack.xs.push(Holder(2))\n'
        '    var v = rack.xs.view_mut()\n', 'rack.xs[1]',
        write='v[1]', other='v[0]', local=True, n=2),
}

OPS = ('arg', 'method', 'part')
CHANGES = ('none', 'part', 'whole', 'other', 'grow', 'clear', 'assign', 'handle')


# A kind whose every call is wrong for a cause of its own, with the open
# issue: its cells are not run (--open-kinds runs them), except the one
# named here, which must still end as it does.
OPEN_KINDS = {
    # A call copies and drops an argument whose part with a `drop` block
    # owns a String: the block runs for the copy as well.
    'drop_string': ('#2907', 'global-arg-none', 'drop-twice'),
}


def held(kind, plc, op, change):
    """The open issue that holds a cell and how the cell ends until it is
    closed (one ending, or the endings before and after a fix that is on
    its way), or None. A cell listed here must still end that way, so the
    list only shrinks.

    #2907: see OPEN_KINDS.
    #1832: the receiver is what `get` lends at a computed index of a
    value with a `nocopy` part or a lock, and the method runs on a copy
    of its bytes (at a constant index the element is lent as its bytes
    and guarded since #2420).
    #2916: the receiver is the object behind a handle that is an element
    of a list, it holds a `nocopy` part or a lock and is lent where it
    lies, and the list is pinned although the object is not in it.
    #2579: a part read through a `shared` handle a call hands out is taken
    for a temporary and dropped."""
    if kind in OPEN_KINDS:
        issue, cell, end = OPEN_KINDS[kind]
        return (issue, (end,)) if '%s-%s-%s' % (plc, op, change) == cell else (issue, None)
    if kind in ('nocopy', 'nocopy_list', 'lock') and op == 'method' and \
            change in ('part', 'whole', 'clear', 'assign') and \
            plc in ('get_computed', 'soa_get_computed'):
        return '#1832', ('invalid',)
    if PLACES[plc]['behind'] and op == 'method' and change in ('grow', 'clear', 'assign') and \
            kind in ('nocopy', 'nocopy_list', 'lock'):
        return '#2916', ('stop: list changed',)
    if plc in ('shared_call', 'shared_temp') and op == 'part':
        if kind in ('drop', 'drop_in_owner', 'nocopy_list'):
            return '#2579', ('after-drop', 'drop-twice')
        if kind == 'lock':
            return '#2579', ('invalid',)
    return None


def program(kind, plc, op, change):
    p = PLACES[plc]
    if op == 'arg' and p['value'] is None:
        return None
    if change == 'whole' and not p['whole']:
        return None
    if change == 'grow' and p['grow'] is None:
        return None
    if change in ('clear', 'assign') and p['lst'] is None:
        return None
    if change == 'handle' and (p['handle'] is None or op == 'part'):
        return None
    if change == 'part' and p['write'] is None:
        return None
    if change == 'none':
        stmt = ''
    elif change == 'part':
        stmt = '%s.r = Res(9)' % p['write']
    elif change == 'whole':
        stmt = '%s = Holder(9)' % p['write']
    elif change == 'other':
        stmt = '%s.r = Res(9)' % p['other']
    elif change == 'handle':
        stmt = p['handle']
    elif change == 'clear':
        stmt = '%s.clear()' % p['lst']
    elif change == 'assign':
        stmt = '%s = []' % p['lst']
    else:
        stmt = p['grow']
    src = declarations(kind) + p['globs']
    if p['local']:
        fn = 'func() { %s }' % stmt
    else:
        src += 'func change() { %s }\n' % stmt
        fn = 'change'
    operand = p['recv'] if op == 'method' else p['value'] if p['value'] else p['recv']
    if op == 'arg':
        call = 'read(%s, %s)' % (operand, fn)
    elif op == 'method':
        call = '%s.peek(%s)' % (operand, fn)
    else:
        call = 'readr(%s.r, %s)' % (operand, fn)
    if p['wrap']:
        ty, given = p['wrap']
        src += 'func through(p: %s) -> String { return %s }\n' % (ty, call)
        call = 'through(%s)' % given
    src += 'func main() {\n    %s    println("before")\n    val got = %s\n' % (p['setup'], call)
    src += '    println("callee reads {got}")\n    println("end")\n}\n'
    return src


def matrix():
    out = []
    for kind in KINDS:
        for plc in PLACES:
            for op in OPS:
                for change in CHANGES:
                    if kind in OPEN_KINDS and not OPEN_ALL and \
                            '%s-%s-%s' % (plc, op, change) != OPEN_KINDS[kind][1]:
                        continue
                    if program(kind, plc, op, change) is not None:
                        out.append(('%s-%s-%s-%s' % (kind, plc, op, change), kind, plc, op, change))
    return out


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def drops(out):
    """What the `drop` blocks and the operation printed: whether the
    operation read the n of a part at or after the tick at which the
    `drop` block of that part ran, and whether the block of one part ran
    twice."""
    dropped, after, twice = {}, False, False
    for line in out.splitlines():
        m = re.match(r'drop (\d+) at (\d+)$', line)
        if m:
            twice = twice or m.group(1) in dropped
            dropped.setdefault(m.group(1), int(m.group(2)))
        m = re.match(r'callee reads (\d+) at (\d+)', line)
        if m and m.group(1) in dropped and dropped[m.group(1)] <= int(m.group(2)):
            after = True
    return after, twice


def outcome(ironc, d, stem, src, valgrind, n):
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'check', stem + '.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc)
    rc, o, e = run([ironc, 'build'] + BUILD_FLAGS + [stem + '.iron', '-o', stem], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:]
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './' + stem], d)
    if 'Invalid read' in e or 'Invalid write' in e or 'Invalid free' in e:
        return 'invalid'
    after, twice = drops(o)
    if after:
        return 'after-drop'
    if twice:
        return 'drop-twice'
    if rc == 0 and re.search(r'^end$', o, re.M):
        if re.search(r'^callee reads %d\b' % n, o, re.M):
            return 'clean'
        if re.search(r'^callee reads 9\b', o, re.M):
            return 'clean-new'
        return 'clean-other: ' + ' / '.join(o.splitlines()[:6])
    m = re.search(r'^iron: (.*)', e, re.M)
    if rc == -6 and m and o.startswith('before\n'):
        return 'stop: ' + m.group(1).strip()[:90]
    return 'rc=%d: %s' % (rc, e.strip()[:200])


RELEASED = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'released')
STOP = 'iron: a part of a value that is in use was released'


def released(args):
    """One fixture of released/: a program that replaces or ends the part
    while the operation runs. It is accepted and stops with the runtime's
    message, in a default and a release build, without a memory error and
    before any `drop` block ran (the last line it prints is `before`)."""
    ironc, work, path, valgrind = args
    name = 'released-' + os.path.basename(path)[:-len('.iron')]
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    shutil.copy(path, os.path.join(d, 'p.iron'))
    problems = []
    rc, o, e = run([ironc, 'check', 'p.iron'], d)
    if rc != 0:
        return name, ['is rejected: ' + (o + e).strip()[:200]], [], 'rejected'
    for flags in ([], ['--release']):
        how = ' '.join(flags) or 'default'
        rc, o, e = run([ironc, 'build'] + flags + ['p.iron', '-o', 'p'], d)
        if rc != 0:
            problems.append('does not build (%s): %s' % (how, (o + e).strip()[-200:]))
            continue
        rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './p'], d)
        if 'Invalid' in e or 'uninitialised' in e:
            problems.append('memory error (%s)' % how)
        elif rc != -6 or STOP not in e:
            problems.append('not stopped where the part is released (%s, exit %d): %s'
                            % (how, rc, ' / '.join(o.splitlines()[-3:])))
        elif o.splitlines()[-1:] != ['before']:
            problems.append('stopped somewhere else (%s): %s' % (how, ' / '.join(o.splitlines()[-3:])))
    return name, [], problems, 'stop' if not problems else 'released-open'


def one(args):
    ironc, work, name, kind, plc, op, change, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    end = outcome(ironc, d, 'p', program(kind, plc, op, change), valgrind, PLACES[plc]['n'])
    problems, opens = [], []
    issue = held(kind, plc, op, change)
    runs_code = KINDS[kind][4]
    behind = PLACES[plc]['behind'] and op == 'method' and change in ('grow', 'clear', 'assign')
    if issue and not end.startswith('rejected'):
        if issue[1] is not None and not end.startswith(issue[1]):
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end))
        end = 'held by %s: %s' % (issue[0], end[:40])
    elif end in ('invalid', 'after-drop', 'drop-twice'):
        opens.append({'invalid': 'reads freed memory',
                      'after-drop': 'reads a part after its drop block ran',
                      'drop-twice': 'the drop block of one part runs twice'}[end])
    elif end.startswith('rejected'):
        if change == 'none':
            problems.append('a near miss is %s' % end)
    elif end.startswith('clean-other'):
        problems.append('ends %s' % end)
    elif end == 'clean':
        # The operation read the value it was lent. After the part was
        # replaced that is a part that was released.
        # (A `nocopy` object without a `drop` block runs nothing when it
        # is released, and what the operation was given of it is kept.)
        if change in ('part', 'whole', 'clear', 'assign') and runs_code and not behind:
            opens.append('reads the part that was released')
    elif end == 'clean-new':
        # The operation is lent the value where it lies (it holds a
        # `nocopy` object or a lock) and read the new part.
        if change not in ('part', 'whole'):
            problems.append('ends %s' % end)
    elif end.startswith('stop: '):
        if change in ('none', 'other', 'handle') or behind:
            problems.append('%s, expected to run to its end' % end)
    else:
        problems.append('ends %s' % end)
    return name, problems, opens, end


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, None, 1
    listing = expect_open = verdicts = False
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--only':
            only = argv[i + 1]; i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--build-flag':
            BUILD_FLAGS.append(argv[i + 1]); i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-open':
            expect_open = True
        elif a == '--verdicts':
            verdicts = True
        elif a == '--open-kinds':
            global OPEN_ALL
            OPEN_ALL = True
        else:
            pos.append(a)
        i += 1
    cells = matrix()
    if only:
        cells = [c for c in cells if only in c[0]]
    cells = cells[::stride]
    if listing:
        for c in cells:
            print(c[0])
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('lent_guard_places_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
        fixtures = sorted(f for f in os.listdir(RELEASED) if f.endswith('.iron'))
        if only:
            fixtures = [f for f in fixtures if only in 'released-' + f]
        elif len(fixtures) < 16:
            print('FAIL only %d fixtures in released/' % len(fixtures))
            return 1
        results += list(ex.map(released, [(ironc, work, os.path.join(RELEASED, f), valgrind)
                                          for f in fixtures]))
    bad = n_open = 0
    tally = {}
    for name, problems, opens, verdict in results:
        key = verdict.split(':')[0]
        tally[key] = tally.get(key, 0) + 1
        if verdicts:
            print('%-52s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d programs: %s; %d open, %d failed' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(tally.items())), n_open, bad))
    if bad:
        return 1
    print('lent_guard_places_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
