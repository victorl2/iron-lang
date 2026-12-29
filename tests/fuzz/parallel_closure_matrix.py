#!/usr/bin/env python3
"""The closures the turns of a parallel `for` run, held to what the body of
the loop may write (#3790).

    parallel_closure_matrix.py IRONC [-jN]

A closure made outside the turn is one closure for every turn. The matrix is
every way it can change what it captured, by every way a turn can come to
run it. Each program is checked twice in every mode of the borrow checker:

  - as it is, where it has to be rejected in each of them (E0208, or E0379
    where the thread rule finds it);
  - with a closure that only reads in place of the one that writes, where
    it has to be accepted with the checker off, except by the routes of
    FIELDS: a function held in a field needs a `threadsafe` type whatever
    it does (E0380, #2437).

The second half holds the rule to closures that race with nothing: state
the turn or the closure made itself, a loop whose turns run one at a time, a
closure no turn runs.

KNOWN names the cells still accepted with the checker off, with the issue
that holds them.
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = '''object Q {
    var s: String
    init() { self.s = "" }
    func put(k: Int) { self.s = "{k}" }
    readonly func size() -> Int { return self.s.len() }
    static func each(f: func(Int) -> Void) {
        for i in range(8) parallel { f(i) }
    }
    func all(f: func(Int) -> Void) { Q.each(f) }
}
interface Shape { func grow(k: Int) }
object Sq impl Shape {
    var s: String
    init() { self.s = "" }
    func grow(k: Int) { self.s = "{k}" }
}
func setv(var t: String, k: Int) { t = "{k}" }
func note(k: Int) { }
func run(f: func(Int) -> Void, k: Int) { f(k) }
func each(f: func(Int) -> Void) {
    for i in range(8) parallel { f(i) }
}
func each_through(f: func(Int) -> Void) { each(f) }
func each_wrapped(f: func(Int) -> Void) {
    val g = func(k: Int) { f(k) }
    for i in range(8) parallel { g(i) }
}
func each_of[T](xs: [T], f: func(T) -> Void) {
    for i in range(xs.len()) parallel { f(xs[i]) }
}
func apply(e: func(func(Int) -> Void) -> Void, f: func(Int) -> Void) { e(f) }
func each_first(fs: [func(Int) -> Void]) {
    for i in range(8) parallel { fs[0](i) }
}
func wrap(f: func(Int) -> Void) -> func(Int) -> Void {
    return func(k: Int) { f(k) }
}
func pass(f: func(Int) -> Void) -> func(Int) -> Void { return f }
func made() -> func(Int) -> Void {
    var n = "start"
    return func(k: Int) { n = "{k}" }
}
var held: func(Int) -> Void = note
object Holder {
    val cb: func(Int) -> Void
    init(cb: func(Int) -> Void) { self.cb = cb }
}
func run_held(h: Holder, k: Int) { h.cb(k) }
enum Job { Run(func(Int) -> Void), Idle }
'''

# What only one route needs. The turns of `go` call a function held in a
# field, an error by itself (#2437): in PRELUDE it would refuse every program.
OF_ROUTE = {
    'field_list': '''object Many {
    var fs: [func(Int) -> Void]
    init() { self.fs = [] }
    func go() {
        for i in range(8) parallel { self.fs[0](i) }
    }
}
''',
}

# What is captured, and a statement that changes it.
WRITES = {
    'assign': ('var n = "s"', 'n = "{k}"', 'note(n.len())'),
    'compound': ('var n = 0', 'n += k', 'note(n)'),
    'field': ('var n = Q()', 'n.s = "{k}"', 'note(n.s.len())'),
    'method': ('var n = Q()', 'n.put(k)', 'note(n.size())'),
    'through_type': ('var n = Q()', 'Q.put(n, k)', 'note(n.size())'),
    'var_argument': ('var n = "s"', 'setv(n, k)', 'note(n.len())'),
    'field_argument': ('var n = Q()', 'setv(n.s, k)', 'note(n.s.len())'),
    'interface': ('var n: Shape = Sq()', 'n.grow(k)', 'note(k)'),
    'map': ('var n = Map[Int, Int]()', 'n.put(k, k)', 'note(n.len())'),
    'builder': ('var n = StringBuilder.new()', 'n.push_str("x")', 'note(n.len())'),
}

# Where in the closure it stands.
PLACES = {
    'body': '{w}',
    'if': 'if k >= 0 {{ {w} }}',
    'defer': 'defer {{ {w} }}',
    'inner': 'val z = func() {{ {w} }}\n        z()',
    'inner_given': 'run(func(j: Int) {{ {w} }}, k)',
    'task': 'val t = spawn("t") {{ {w} }}\n        await t',
}

LOOP = 'for i in range(8) parallel { %s }'

# How a turn comes to run the closure `f`.
ROUTES = {
    'called': LOOP % 'f(i)',
    'second_name': 'val g = f\n    ' + LOOP % 'g(i)',
    'third_name': 'val g = f\n    val h = g\n    ' + LOOP % 'h(i)',
    'name_in_turn': LOOP % '\n        val g = f\n        g(i)\n   ',
    'in_closure': 'val g = func(k: Int) { f(k) }\n    ' + LOOP % 'g(i)',
    'given_in_closure': 'val g = func(k: Int) { run(f, k) }\n    ' + LOOP % 'g(i)',
    'in_lambda_of_turn': LOOP % '\n        val g = func(k: Int) { f(k) }\n        g(i)\n   ',
    'in_task_of_turn': LOOP % '\n        val t = spawn("t") { f(i) }\n        await t\n   ',
    'given': LOOP % 'run(f, i)',
    'assigned': 'var g = func(k: Int) { note(k) }\n    g = f\n    ' + LOOP % 'g(i)',
    'match': 'val c = 1\n    val g = match c {\n        1 -> f\n        else -> note\n    }\n    '
             + LOOP % 'g(i)',
    'list': 'val fs = [note, f]\n    ' + LOOP % 'fs[1](i)',
    'list_push': 'var fs: [func(Int) -> Void] = []\n    fs.push(f)\n    ' + LOOP % 'fs[0](i)',
    'list_copy': 'val fs = [f]\n    val gs = fs.copy()\n    ' + LOOP % 'gs[0](i)',
    'list_loop': 'val fs = [f]\n    ' + LOOP % 'for g in fs { g(i) }',
    'map': 'var fs = Map[Int, func(Int) -> Void]()\n    fs.put(1, f)\n    ' + LOOP % 'fs.get(1)(i)',
    'returned': 'val g = pass(f)\n    ' + LOOP % 'g(i)',
    'wrapped': 'val g = wrap(f)\n    ' + LOOP % 'g(i)',
    'wrapped_in_turn': LOOP % '\n        val g = wrap(f)\n        g(i)\n   ',
    'tuple': 'val (g, z) = (f, 1)\n    note(z)\n    ' + LOOP % 'g(i)',
    'global': 'held = f\n    ' + LOOP % 'held(i)',
    'handed_out': 'val g = func() -> func(Int) -> Void { return f }\n    ' + LOOP % 'g()(i)',
    'field_second_name': 'val h = Holder(f)\n    val g = h.cb\n    ' + LOOP % 'g(i)',
    'object_given': 'val h = Holder(f)\n    ' + LOOP % 'run_held(h, i)',
    'field_list': 'var m = Many()\n    m.fs.push(f)\n    m.go()',
    'enum': 'val e = Job.Run(f)\n    ' + LOOP % 'match e {\n        Run(g) -> { g(i) }\n'
            '        Idle -> { note(1) }\n    }',
    'elements_twice': 'val fs = [f, f]\n    for g in fs parallel { g(1) }',
    'higher_order': 'apply(each, f)',
    'nested_loop': 'val g = f\n    for a in range(2) parallel { ' + LOOP % 'g(i)' + ' }',
    'each': 'each(f)',
    'each_through': 'each_through(f)',
    'each_wrapped': 'each_wrapped(f)',
    'each_generic': 'each_of([1, 2, 3], f)',
    'each_list': 'each_first([f])',
    'each_static': 'Q.each(f)',
    'each_method': 'var o = Q()\n    o.all(f)',
    'each_closure': 'val e = func(h: func(Int) -> Void) { ' + LOOP % 'h(i)' + ' }\n    e(f)',
    'each_in_closure': 'val g = func(k: Int) { each(f) }\n    g(1)',
}

OFF = ['--borrow-check=off']

# (write, place, route) -> issue; `*` is any.
KNOWN = {('*', '*', r): 3798 for r in
         ('enum', 'elements_twice', 'higher_order')}

# The routes by a field, where the closure that reads is refused as well.
FIELDS = ('field_second_name', 'object_given', 'field_list')

ACCEPTED = {
    'closure_state': '''val f = func(k: Int) {
        var t = 0
        var q = Q()
        val add = func(j: Int) {
            t += j
            q.put(j)
        }
        val g = add
        g(k)
        run(add, k)
        val hs = [add]
        hs[0](k)
        val m = made()
        m(k)
    }
    %s
    each(f)''' % (LOOP % 'f(i)'),
    'turn_state': LOOP % '''
        var t = 0
        var q = Q()
        val add = func(j: Int) {
            t += j
            q.put(j)
        }
        val g = add
        g(i)
        run(add, i)
        for j in range(3) { run(g, j) }
        val hs = [add]
        for h in hs { h(i) }
        val m = made()
        m(i)
        val w = wrap(add)
        w(i)
        val r = func() {
            val b = add
            b(1)
        }
        r()
   ''',
    'one_turn_at_a_time': '''var q = Q()
    val m = Mutex(0)
    val f = func(k: Int) { q.put(k) }
    val h = f
    %s''' % (LOOP % '''
        val g = m.lock()
        h(i)
        g.set(i)
   '''),
    'value_in_a_lock': '''val m = Mutex(0)
    val f = func(k: Int) {
        val g = m.lock()
        g.set(g.get() + k)
    }
    val h = f
    %s
    each(f)''' % (LOOP % 'h(i)'),
    'no_turn_runs_it': '''var n = 0
    val f = func(k: Int) { n += k }
    f(1)
    run(f, 2)
    for i in range(3) { f(i) }
    %s
    f(n)''' % (LOOP % 'note(i)'),
    'calls_itself': '''var f = func(k: Int) { note(k) }
    f = func(k: Int) { if k > 0 { f(k - 1) } }
    f(1)
    val g = f
    %s''' % (LOOP % 'g(1)'),
    'each_turn_its_own': '''var a = 0
    var b = 0
    val fs = [func() { a = 1 }, func() { b = 1 }]
    for f in fs parallel { f() }''',
    'function': '''val f = note
    %s
    each(note)''' % (LOOP % '\n        f(i)\n        run(note, i)\n   '),
}


def program(write, place, route):
    decl, change, read = WRITES[write]
    def text(stmt):
        return '%sfunc main() {\n    %s\n    val f = func(k: Int) {\n        %s\n    }\n    %s\n}\n' % (
            PRELUDE + OF_ROUTE.get(route, ''), decl, PLACES[place].format(w=stmt), ROUTES[route])
    return text(change), text(read)


def codes(ironc, path, mode):
    run = subprocess.run([ironc, 'check'] + mode + [path], capture_output=True, text=True, timeout=120)
    return sorted(set(re.findall(r'^error\[(E\d+)\]', run.stdout + run.stderr, re.M))), run.returncode


def known(cell):
    for pattern, issue in KNOWN.items():
        if all(p in ('*', c) for p, c in zip(pattern, cell)):
            return issue
    return None


def main():
    ironc = os.path.abspath(sys.argv[1])
    jobs = next((int(a[2:]) for a in sys.argv if a.startswith('-j')), 4)
    # Every write in the body by every route, and every place by the routes
    # of each kind: what a place hides does not depend on the route.
    cells = [(w, 'body', r) for w in WRITES for r in ROUTES]
    cells += [(w, p, r) for w in WRITES for p in PLACES if p != 'body'
              for r in ('called', 'second_name', 'each')]
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        def write_file(name, text):
            path = os.path.join(tmp, name + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            return path

        def cell(c):
            name = '_'.join(c)
            racy, reads = (write_file(name + s, t) for s, t in zip(('', '_reads'), program(*c)))
            issue = known(c)
            for mode in (OFF, ['--borrow-check=on'], ['--borrow-check=strict']):
                got, _ = codes(ironc, racy, mode)
                race = [g for g in got if g in ('E0208', 'E0379', 'E0380')]
                # Another code with the checker off is an error of the
                # generator's; the checked modes have more to say.
                held = race and (mode != OFF or race == got)
                if mode != OFF or not issue:
                    if not held:
                        return '%s %s: got %s, want E0208 or E0379' % (name, mode, got)
                elif got:
                    return '%s: rejected now (%s): take it out of KNOWN (#%s)' % (name, got, issue)
            got, rc = codes(ironc, reads, OFF)
            want = ['E0380'] if c[2] in FIELDS else []
            if got != want or bool(rc) != bool(want):
                return '%s with a closure that reads: got %s, want %s' % (name, got, want)
            return None

        def accepted(item):
            name, body = item
            got, rc = codes(ironc, write_file('ok_' + name, PRELUDE + 'func main() {\n    ' + body + '\n}\n'), OFF)
            return 'accepted/%s: got %s' % (name, got) if got or rc else None

        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            bad += [b for b in pool.map(cell, cells) if b]
            bad += [b for b in pool.map(accepted, ACCEPTED.items()) if b]
    for b in bad:
        print('FAIL ' + b)
    print('%d closures that write and as many that read, %d accepted programs, %d wrong'
          % (len(cells), len(ACCEPTED), len(bad)))
    if bad:
        return 1
    print('parallel_closure_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
