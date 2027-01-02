#!/usr/bin/env python3
"""An element of a list lent to a `?*T` parameter is lent as to a `*T` one (#2766).

The address of an element of a growable list, or of anything stored in
one, is lent to one call (manual 6.4): the call pins the list, and the
pointer has the generation of the call, so a copy the callee keeps is
stale once the call has returned. Before #2766 the call saw the lend only
when the parameter was `*T`: for a `?*T` parameter the argument is the
optional built around the address, the list was not pinned and the pointer
did not end with the call. A callee that grew the list and then read the
pointer read freed memory in a build without the checker.

This writes one program for every combination that makes sense of

  place   what is lent (PLACES below): an element of a global list, of a
          local one, of a list in a field, in a list, behind a shared
          handle, of a list laid out in columns, of a list of numbers, of
          interface values; a field of an element, a field of an object in
          an element, an element of an array of fixed size in an element;
          an element of a list given as a `var` parameter; a `var`
          narrowed from an optional
  callee  who takes the pointer (CALLEES below): a function, its second
          parameter, a method, a method of a generic object, a method
          behind an interface, a lambda, a function value, a function of
          seventeen parameters, a function given the place twice
  action  grow    the callee changes the list, then reads the pointer
          keep    the callee returns the pointer, the caller changes the
                  list and reads it
          store   the callee stores the pointer in a global, the caller
                  changes the list and reads it
          keep_small, store_small
                  the same with a callee small enough to be inlined: the
                  call is kept, since with the body in the caller the
                  pointer would not end with the call (#2754)
          quiet   the callee reads the pointer; the caller changes the
                  list and calls again

each once with `?*T` and once with `*T` (the reference), and requires

  - no invalid read or write under valgrind in a build without the checker, for both;
  - the `?*T` program ends as its `*T` twin does: stopped by the pin of
    the list, stopped as a stale pointer, or run to its end with the same
    output;
  - of the reference rows over a list: `grow` is stopped by the pin,
    `keep` and `store` as a stale pointer, `quiet` runs to its end;
  - `grow` over a list is E0377 with the checker on and strict, for every
    callee, the method behind an interface too (#2788);
  - `ironc check`, `--borrow-check=on` and `--borrow-check=strict` give
    the `?*T` program the errors of its twin.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--build-flag FLAG]...

--build-flag gives `ironc build` a flag (--release, --no-optimize, --debug).
--stride N takes every Nth cell (the suite runs a part; the whole matrix
is run by hand when the lend of a call changes). --expect-open is for a
compiler from before #2766: a cell that differs from its twin is counted
with what valgrind says of it and is no failure. --verdicts prints every
cell.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BUILD_FLAGS = []
STALE = 'stale pointer dereference'
PIN = 'list changed while a pointer to one of its elements is in use'

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Inner {
    var note: String
    init(i: Int) { self.note = name(i + 50) }
}
object Holder {
    var note: String
    var n: Int
    var inner: Inner
    var fixed: [Int; 3]
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
        self.inner = Inner(i)
        self.fixed = [i, i + 1, i + 2]
    }
}
object Cell {
    var note: String
    var n: Int
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
    }
}
object Shelf {
    var items: [Holder]
    init() { self.items = [Holder(1), Holder(2)] }
}

var xs: [Holder] = [Holder(1), Holder(2)]
var xss: [[Holder]] = [[Holder(1), Holder(2)], [Holder(3)]]
var g: Shelf = Shelf()
var sh: shared Shelf = shared Shelf()
var ss: [Cell, layout: soa] = [Cell(1), Cell(2)]
var ns: [Int] = [7, 8]
var shapes: [Shape] = [Circle(name(1)), Circle(name(2))]

func pad(n0: Int) -> Int {
    var n = n0
    for i in range(3) { n += i }
    if n > 100 { println("big") }
    return n
}

func chg() {
    for i in range(40) {
        xs.push(Holder(i))
        xss[0].push(Holder(i))
        g.items.push(Holder(i))
        sh.items.push(Holder(i))
        ss.push(Cell(i))
        ns.push(i)
        shapes.push(Circle(name(i)))
    }
}
'''

# place: (the place lent, its type, how a pointer `p` to it is read as a
# String, lines of main before the call, the change when it is not chg(),
# what stands around the call, the place is in a list)
PLACES = {
    'global': ('xs[0]', 'Holder', '%s.note.upper()', '', None, None, True),
    'local': ('ls[0]', 'Holder', '%s.note.upper()',
              '    var ls: [Holder] = [Holder(1), Holder(2)]\n    ls.push(Holder(3))\n',
              'for i in range(40) { ls.push(Holder(i)) }', None, True),
    'field': ('g.items[0]', 'Holder', '%s.note.upper()', '', None, None, True),
    'inner': ('xss[0][1]', 'Holder', '%s.note.upper()', '', None, None, True),
    'shared': ('sh.items[0]', 'Holder', '%s.note.upper()', '', None, None, True),
    'soa': ('ss[0]', 'Cell', '%s.note.upper()', '', None, None, True),
    'soa_part': ('ss[0].note', 'String', '%s.upper()', '', None, None, True),
    'numbers': ('ns[0]', 'Int', '"{%s}"', '', None, None, True),
    'iface': ('shapes[0]', 'Shape', '%s.label().upper()', '', None, None, True),
    'part': ('xs[0].note', 'String', '%s.upper()', '', None, None, True),
    'deep_part': ('xs[0].inner.note', 'String', '%s.upper()', '', None, None, True),
    'plain_part': ('xs[0].n', 'Int', '"{%s}"', '', None, None, True),
    'fixed': ('xs[0].fixed[1]', 'Int', '"{%s}"', '', None, None, True),
    'var_param': ('l[0]', 'Holder', '%s.note.upper()', '', None, 'var_param', True),
    'narrowed': ('o', 'Holder', '%s.note.upper()', '    var o: Holder? = Holder(1)\n',
                 'o = Holder(9)', 'narrowed', False),
}
CALLEES = ('func', 'second', 'method', 'generic', 'iface', 'lambda', 'value', 'many', 'twice')
ACTIONS = ('grow', 'keep', 'store', 'keep_small', 'store_small', 'quiet')


def read(ptr, kind, reader, indent):
    """The statement that reads the pointee of `ptr` and prints it."""
    text = 'println(%s)' % (reader % ptr)
    if kind == '?*':
        return '%sif %s != null { %s }\n' % (indent, ptr, text)
    return '%s%s\n' % (indent, text)


def program(place, callee, action, kind):
    elem, ty, reader, before, change, around, _ = PLACES[place]
    pt = kind + ty
    if place in ('local', 'narrowed') and action == 'grow':
        return None         # nothing but the function reaches the place
    if change is None:
        change = 'chg()'
    params = {
        'func': 'p: %s' % pt,
        'second': 'k: Int, p: %s' % pt,
        'method': 'p: %s' % pt,
        'generic': 'p: %s' % pt,
        'iface': 'p: %s' % pt,
        'lambda': 'p: %s' % pt,
        'value': 'p: %s' % pt,
        'many': ', '.join('a%d: Int' % i for i in range(16)) + ', p: %s' % pt,
        'twice': 'p: %s, r: %s' % (pt, pt),
    }[callee]
    args = {
        'second': '1, %s',
        'many': ', '.join('%d' % i for i in range(16)) + ', %s',
        'twice': '%s, ' + elem,
    }.get(callee, '%s') % elem
    if action == 'grow':
        ret = ''
        body = '        chg()\n' + read('p', kind, reader, '        ')
    elif action in ('keep', 'keep_small'):
        ret = ' -> %s' % pt
        body = ('        pad(1)\n' if action == 'keep' else '') + '        return p\n'
    elif action in ('store', 'store_small'):
        ret = ''
        body = ('        pad(1)\n' if action == 'store' else '') + '        slot = p\n'
    else:
        ret = ''
        body = read('p', kind, reader, '        ')
    src = HEAD + 'var slot: ?*%s = null\n' % ty
    target = 'take'
    if callee in ('func', 'second', 'value', 'many', 'twice'):
        src += 'func take(%s)%s {\n%s}\n' % (params, ret, body)
    elif callee == 'method':
        src += ('object Tool {\n    val k: Int\n    func take(%s)%s {\n%s    }\n}\n'
                'var tool: Tool = Tool(1)\n' % (params, ret, body))
        target = 'tool.take'
    elif callee == 'generic':
        src += ('object GTool[K] {\n    val k: K\n    func take(%s)%s {\n%s    }\n}\n'
                'var gtool: GTool[Int] = GTool[Int](1)\n' % (params, ret, body))
        target = 'gtool.take'
    elif callee == 'iface':
        src += ('interface Job { func take(%s)%s }\n'
                'object Worker impl Job {\n    val k: Int\n    func take(%s)%s {\n%s    }\n}\n'
                'var job: Job = Worker(1)\n' % (params, ret or ' -> Void', params,
                                               ret or ' -> Void', body))
        target = 'job.take'
    lines = before
    if callee == 'lambda':
        lines += '    val f = func(%s)%s {\n%s    }\n' % (params, ret, body)
        target = 'f'
    elif callee == 'value':
        lines += '    val f = take\n'
        target = 'f'
    call = '%s(%s)' % (target, args)
    if action == 'grow':
        lines += '    %s\n' % call
    elif action in ('keep', 'keep_small'):
        lines += '    val q = %s\n    %s\n' % (call, change) + read('q', '?*' if kind == '?*' else '*',
                                                                 reader, '    ')
    elif action in ('store', 'store_small'):
        lines += ('    %s\n    %s\n    val q = slot\n' % (call, change)
                  + read('q', '?*', reader, '    '))
    else:
        lines += '    %s\n    %s\n    %s\n' % (call, change, call)
    lines += '    println("end")\n'
    if around == 'var_param':
        src += 'func mid(var l: [Holder]) {\n%s}\nfunc main() {\n    mid(xs)\n}\n' % lines
    elif around == 'narrowed':
        rest = lines[len(before):]
        inner = ''.join('    ' + ln + '\n' for ln in rest.rstrip('\n').split('\n'))
        src += 'func main() {\n%s    if o != null {\n%s    }\n}\n' % (before, inner)
    else:
        src += 'func main() {\n%s}\n' % lines
    return src


def matrix():
    out = []
    for place in PLACES:
        for callee in CALLEES:
            for action in ACTIONS:
                if program(place, callee, action, '?*') is not None:
                    out.append(('%s-%s-%s' % (place, callee, action), place, callee, action))
    return out


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, d, stem, src, valgrind):
    """(errors of the three modes, how the unchecked build ends, its output)."""
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    codes = []
    for mode in ('--borrow-check=off', '--borrow-check=on', '--borrow-check=strict'):
        rc, o, e = run([ironc, 'check'] + ([mode] if mode else []) + [stem + '.iron'], d)
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        codes.append('timeout' if rc == -99 else ','.join(found) or ('ok' if rc == 0 else 'rc=%d' % rc))
    if codes[0] != 'ok':
        return codes, 'rejected', ''
    rc, o, e = run([ironc, 'build', '--borrow-check=off'] + BUILD_FLAGS + [stem + '.iron', '-o', stem], d)
    if rc != 0:
        return codes, 'no-build: ' + (o + e).strip()[-300:], ''
    cmd = ['./' + stem]
    if valgrind:
        cmd = [valgrind, '-q', '--error-exitcode=9'] + cmd
    rc, o, e = run(cmd, d)
    if 'Invalid read' in e or 'Invalid write' in e:
        end = 'invalid'
    elif PIN in e:
        end = 'pin'
    elif STALE in e:
        end = 'stale'
    elif rc == 0:
        end = 'clean'
    else:
        end = 'rc=%d: %s' % (rc, e.strip()[:200])
    return codes, end, o


def one(args):
    ironc, work, name, place, callee, action, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    ref = outcome(ironc, d, 'ref', program(place, callee, action, '*'), valgrind)
    opt = outcome(ironc, d, 'opt', program(place, callee, action, '?*'), valgrind)
    problems = []       # the matrix or the reference is wrong
    opens = []          # what #2766 closed
    if ref[1] == 'invalid' or ref[1].startswith('no-build') or ref[1].startswith('rc='):
        problems.append('reference: %s' % ref[1])
    if ref[1] != 'rejected' and PLACES[place][6]:
        want = {'grow': 'pin', 'quiet': 'clean'}.get(action, 'stale')
        if ref[1] != want:
            problems.append('reference ends %s, expected %s' % (ref[1], want))
        # A callee that changes the list is reported however it is reached (#2788).
        if action == 'grow' and ref[0][1:] != ['E0377', 'E0377']:
            problems.append('reference grows the list, and is %s' % '/'.join(ref[0]))
    if opt[1].startswith('no-build') or opt[1].startswith('rc='):
        problems.append('?*: %s' % opt[1])
    elif opt[1] != ref[1] or opt[2] != ref[2]:
        opens.append('?* ends %s, * ends %s' % (opt[1], ref[1]))
    if opt[0] != ref[0]:
        problems.append('check: ?* %s, * %s' % ('/'.join(opt[0]), '/'.join(ref[0])))
    verdict = '%s %s | %s %s' % ('/'.join(ref[0]), ref[1], '/'.join(opt[0]), opt[1])
    return name, problems, opens, verdict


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
        print('optional_ptr_lent_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
    bad = n_open = 0
    for name, problems, opens, verdict in results:
        if verdicts:
            print('%-28s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d cells, %d differ from their twin, %d failed' % (len(results), n_open, bad))
    if bad:
        return 1
    print('optional_ptr_lent_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
