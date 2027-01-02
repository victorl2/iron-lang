#!/usr/bin/env python3
"""A list changed through an interface while a call holds an element of it (#2788).

A call that is given the address of an element of a growable list holds the
list (manual 6.4, 6.9.7): what changes the list before it returns is E0377
where borrow checking is on, and stops the program at the pin of the list
where it is off. A change made by a method called through an interface was
accepted.

This writes one program for every combination that makes sense of

  place   what is lent (PLACES): an element of a global list, a field of
          one, an element of a list in a field, in a list, behind a shared
          handle, in columns, of numbers, an element of a list given as a
          `var` parameter
  route   where the method is called (ROUTES): it is the callee and is
          given the element; the callee calls it; a function the callee
          calls; a method that is given the interface value; a function
          given by name; a lambda given to the callee, or bound to a `val`;
          an operand written after the element; an implementation that
          calls it through a second interface; a `drop` block
  change  what the method does (CHANGES): adds, inserts, pops, removes,
          clears, replaces the list; assigns an element, changes another
          list, or only reads

and the same with the object type in the place of the interface, which is
the reference. It requires of each pair

  - `check` with the checker off, on and strict gives the two programs the
    same error codes;
  - a program that stops at the pin when it is built without the checker is
    E0377 with it, and one that is accepted runs to its end;
  - the changes that leave the list as it is (QUIET) are accepted, but for
    a later operand that another rule refuses (LATER), and for a list that is
    an element given another value by a constant index, which is refused
    when the code names the function too.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--shard K/N] [--verdicts]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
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
var ss: [Holder, layout: soa] = [Holder(1), Holder(2)]
var ns: [Int] = [7, 8]
var other: [Holder] = [Holder(5), Holder(6)]
var seen = 0
'''

# place: (the element lent, the list, the pointee, how `p` is read, a new
# element, a new list)
H, HL = 'Holder(9)', '[Holder(8)]'
PLACES = {
    'global': ('xs[0]', 'xs', 'Holder', 'p.note.len()', H, HL),
    'part': ('xs[0].note', 'xs', 'String', 'p.len()', H, HL),
    'field': ('g.items[0]', 'g.items', 'Holder', 'p.note.len()', H, HL),
    'inner': ('xss[0][1]', 'xss[0]', 'Holder', 'p.note.len()', H, HL),
    'outer': ('xss[0][1]', 'xss', 'Holder', 'p.note.len()', HL, '[[Holder(8)]]'),
    'shared': ('sh.items[0]', 'sh.items', 'Holder', 'p.note.len()', H, HL),
    'soa': ('ss[0].note', 'ss', 'String', 'p.len()', H, HL),
    'numbers': ('ns[0]', 'ns', 'Int', '"{p}".len()', '3', '[4]'),
    'var_param': ('l[0]', 'xs', 'Holder', 'p.note.len()', H, HL),
}
CHANGES = {
    'push': 'for i in range(40) { %(list)s.push(%(new)s) }',
    'insert': '%(list)s.insert(0, %(new)s)',
    'pop': '%(list)s.pop()',
    'remove': '%(list)s.remove(0)',
    'clear': '%(list)s.clear()',
    'replace': '%(list)s = %(fresh)s',
    'assign': '%(list)s[1] = %(new)s',
    'other': 'for i in range(40) { other.push(Holder(i)) }',
    'read': 'seen += %(list)s.len()',
}
QUIET = ('assign', 'other', 'read')
# A later operand that is a call through an interface: the rule for a place
# that a later operand changes reads what an implementation does without the
# index (`xs[1] = v` beside `xs[0]`), and takes an element of a `var`
# parameter to be reached by any write of a global. `use(xs[0], job.take())`
# is then E0377 with this message where the object type is accepted.
LATER = 'changed by a later operand before the call uses it'

# route: (the parameters and the result of the method, what it does besides
# the change, declarations, lines of main, the call). %(job)s is the type
# the method is called on, %(el)s the element, %(pt)s the pointee.
ROUTES = {
    'callee': ('p: *%(pt)s', '', 'seen += %(read)s', '', '', 'job.take(%(el)s)'),
    'in_callee': ('', '', '', '''func use(p: *%(pt)s) {
    job.take()
    seen += %(read)s
}
''', '', 'use(%(el)s)'),
    'deep': ('', '', '', '''func mid() { job.take() }
func use(p: *%(pt)s) {
    mid()
    seen += %(read)s
}
''', '', 'use(%(el)s)'),
    'method_given': ('', '', '', '''object Tool {
    val k: Int
    func use(p: *%(pt)s, var j: %(job)s) {
        j.take()
        seen += %(read)s
    }
}
var tool: Tool = Tool(1)
''', '', 'tool.use(%(el)s, job)'),
    'given_name': ('', '', '', '''func mid() { job.take() }
func use(p: *%(pt)s, f: func() -> Void) {
    f()
    seen += %(read)s
}
''', '', 'use(%(el)s, mid)'),
    'given_lambda': ('', '', '', '''func use(p: *%(pt)s, f: func() -> Void) {
    f()
    seen += %(read)s
}
''', '', 'use(%(el)s, func() { job.take() })'),
    'bound_lambda': ('', '', '', '''func use(p: *%(pt)s, f: func() -> Void) {
    f()
    seen += %(read)s
}
''', '    val f = func() { job.take() }\n', 'use(%(el)s, f)'),
    'operand': ('', ' -> Int', 'return 1', '''func use(p: *%(pt)s, k: Int) { seen += %(read)s + k }
''', '', 'use(%(el)s, job.take())'),
    'second': ('', '', '', '''interface Outer { func go() -> Void }
object Runs impl Outer {
    val k: Int
    func go() -> Void { job.take() }
}
var outer: %(outer)s = Runs(1)
func use(p: *%(pt)s) {
    outer.go()
    seen += %(read)s
}
''', '', 'use(%(el)s)'),
    'drop': ('', '', '', '''object Bell {
    val k: Int
    drop { job.take() }
}
func use(p: *%(pt)s) {
    if seen >= 0 {
        val b = Bell(1)
        seen += b.k
    }
    seen += %(read)s
}
''', '', 'use(%(el)s)'),
}


def program(place, route, change, iface):
    el, lst, pt, read, new, fresh = PLACES[place]
    params, ret, after, decls, lines, call = ROUTES[route]
    words = {
        'el': el, 'list': lst, 'pt': pt, 'read': read, 'new': new, 'fresh': fresh,
        'job': 'Job' if iface else 'Worker', 'outer': 'Outer' if iface else 'Runs',
    }
    body = ''.join('        %s\n' % s for s in (CHANGES[change], after) if s)
    src = HEAD + 'interface Job { func take(%s)%s }\n' % (params, ret or ' -> Void')
    src += ('object Worker impl Job {\n    val k: Int\n    func take(%s)%s {\n%s    }\n}\n'
            'object Idle impl Job {\n    val k: Int\n    func take(%s)%s { %s }\n}\n'
            'var job: %%(job)s = Worker(1)\n'
            % (params, ret or ' -> Void', body, params, ret or ' -> Void',
               'return 0' if ret else 'seen += 1'))
    src += decls
    run = '%s    %s\n    println("end")\n' % (lines, call)
    if place == 'var_param':
        src += 'func mid_list(var l: [Holder]) {\n%s}\nfunc main() {\n    mid_list(xs)\n}\n' % run
    else:
        src += 'func main() {\n%s}\n' % run
    return src % words


def matrix():
    return [('%s-%s-%s' % (p, r, c), p, r, c) for p in PLACES for r in ROUTES for c in CHANGES]


def run(cmd, cwd):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300,
                           errors='replace')
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return -99, 'TIMEOUT'


def codes_of(ironc, d, stem):
    out = []
    for mode in ('off', 'on', 'strict'):
        rc, text = run([ironc, 'check', '--borrow-check=' + mode, stem + '.iron'], d)
        later = LATER in text
        found = sorted(set(re.findall(r'error\[(E\d+)\]', text)))
        out.append(','.join(found) or ('ok' if rc == 0 else 'rc=%d' % rc))
    return out, later


def one(job):
    ironc, work, name, place, route, change = job
    d = os.path.join(work, name)
    os.makedirs(d)
    codes, later = {}, {}
    for stem, iface in (('direct', False), ('iface', True)):
        with open(os.path.join(d, stem + '.iron'), 'w') as f:
            f.write(program(place, route, change, iface))
        codes[stem], later[stem] = codes_of(ironc, d, stem)
    problems = []
    refused = (route == 'operand' and change in QUIET and later['iface'] and
               codes['iface'] == ['ok', 'E0377', 'E0377'] and
               codes['direct'] in (['ok'] * 3, codes['iface']))
    if codes['iface'] != codes['direct'] and not refused:
        problems.append('interface %s, object %s' % ('/'.join(codes['iface']),
                                                     '/'.join(codes['direct'])))
    quiet = change in QUIET and (place, change) != ('outer', 'assign')
    if quiet and codes['iface'] != ['ok'] * 3 and not refused:
        problems.append('a correct program is refused: %s' % '/'.join(codes['iface']))
    end = 'not built'
    if codes['iface'][0] == 'ok':
        rc, text = run([ironc, 'build', '--borrow-check=off', 'iface.iron', '-o', 'iface'], d)
        if rc != 0:
            problems.append('no build: ' + text.strip()[-300:])
        else:
            rc, text = run(['./iface'], d)
            end = 'pin' if PIN in text else 'clean' if rc == 0 else 'rc=%d %s' % (rc, text[-200:])
            accepted = codes['iface'][1:] == ['ok', 'ok']
            if end == 'pin' and codes['iface'][1:] != ['E0377', 'E0377']:
                problems.append('stops at the pin, and is %s' % '/'.join(codes['iface']))
            elif accepted and end != 'clean':
                problems.append('accepted, and ends %s' % end)
            elif end not in ('pin', 'clean'):
                problems.append('ends %s' % end)
    shutil.rmtree(d)
    return name, problems, '%s %s' % ('/'.join(codes['iface']), end)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc', nargs='?')
    ap.add_argument('work', nargs='?')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--shard', default='0/1')
    ap.add_argument('--verdicts', action='store_true')
    a = ap.parse_args()
    k, n = (int(x) for x in a.shard.split('/'))
    cells = [c for c in matrix() if not a.only or a.only in c[0]][::a.stride][k::n]
    if a.list:
        print('\n'.join(c[0] for c in cells))
        return 0
    ironc, work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=a.j) as ex:
        results = list(ex.map(one, [(ironc, work) + c for c in cells]))
    bad = pins = 0
    for name, problems, verdict in results:
        if a.verdicts:
            print('%-32s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        bad += bool(problems)
        pins += verdict.endswith(' pin')
    print('%d cells, %d stop at the pin without the checker, %d failed' % (len(results), pins, bad))
    if bad or not results:
        return 1
    print('lent_element_iface_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
