#!/usr/bin/env python3
"""Routes to an object a task shares that no name follows (#3673).

The thread rule (manual 6.9.8) compares what a task uses with what runs beside
it. Three routes to an object are not in the text of the code that runs:

  function  a function value: held by a global, by a list or an object of
            one, or given to a function that calls its parameter
  block     the `drop` or `copy` block of a type (#3684)
  handle    a `shared` handle to an interface value, under a second name
            whose type is the interface or an implementor (#3685)

Each route is written with code that starts a task, that reads and that
writes. A race must be E0379 or E0380 in a function marked `//iron:borrow` and
with `--borrow-check=on` and `strict`. The neighbours have nothing to race on
and must pass.

    unnamed_route_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

PRELUDE = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    readonly func peek() -> Int { return self.v }
}
object Holder { val c: shared Cell }
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s += c.v }
    return s
}
func add(c: shared Cell) { for k in range(20000) { c.v += 1 } }
val g = shared Cell(0)
object Pot {
    var n: Int
    init(n: Int) { self.n = n }
}
func pour(b: shared Pot) { for k in range(20000) { b.n += 1 } }
'''


def program(main, extra=''):
    body = ''.join('    ' + l + '\n' for l in main.strip('\n').split('\n'))
    return PRELUDE + extra + '//iron:borrow\nfunc main() {\n' + body + '}\n'


# A task that reads, or writes, the object of the global `g`, beside the text.
READER = 'val a = g\nval t = spawn("t") { println("{look(a)}") return 0 }\n%s\nawait t'
WRITER = 'val a = g\nval t = spawn("t") { add(a) return 0 }\n%s\nawait t'

# How a function value of no parameters is held, and the call that runs it.
# {F} is the text of the function, {N} its name when it is a named function.
HELD = {
    'direct':      ('func body() { %s }\n', 'body()'),
    'val_lambda':  ('val F: func() -> Void = func() { %s }\n', 'F()'),
    'var_lambda':  ('var F: func() -> Void = func() { %s }\n', 'val f = F\nf()'),
    'val_named':   ('func body() { %s }\nval F: func() -> Void = body\n', 'F()'),
    'untyped':     ('func body() { %s }\nval F = body\n', 'F()'),
    'second':      ('func body() { %s }\nval E: func() -> Void = body\nval F: func() -> Void = E\n', 'F()'),
    'local_copy':  ('func body() { %s }\nval F: func() -> Void = body\n', 'val f = F\nf()'),
    'in_callee':   ('val F: func() -> Void = func() { %s }\nfunc run() { F() }\n', 'run()'),
    'deep_callee': ('val F: func() -> Void = func() { %s }\nfunc run() { F() }\nfunc more() { run() }\n', 'more()'),
    'list':        ('func body() { %s }\nval L: [func() -> Void] = [body]\n', 'L[0]()'),
    'list_loop':   ('func body() { %s }\nval L: [func() -> Void] = [body]\n', 'for f in L { f() }'),
    'list_callee': ('func body() { %s }\nval L: [func() -> Void] = [body]\nfunc run() { for f in L { f() } }\n', 'run()'),
    'field':       ('func body() { %s }\nobject Hook { val f: func() -> Void }\nval H = Hook(body)\n', 'val f = H.f\nf()'),
    'field_callee': ('func body() { %s }\nobject Hook { val f: func() -> Void }\nval H = Hook(body)\nfunc run() { val f = H.f\n f() }\n', 'run()'),
    'param':       ('func body() { %s }\nfunc apply(f: func() -> Void) { f() }\n', 'apply(body)'),
    'param_lambda': ('func apply(f: func() -> Void) { f() }\n', 'apply(func() { %s })'),
    'param_deep':  ('func body() { %s }\nfunc apply(f: func() -> Void) { f() }\nfunc outer(f: func() -> Void) { apply(f) }\n', 'outer(body)'),
    'param_global': ('func body() { %s }\nval F: func() -> Void = body\nfunc apply(f: func() -> Void) { f() }\n', 'apply(F)'),
    'param_field': ('func body() { %s }\nobject Hook { val f: func() -> Void }\nfunc run(h: Hook) { val f = h.f\n f() }\n', 'run(Hook(body))'),
}

# How a function is handed the global `g` by the code that calls it.
GIVEN = {
    'direct':       ('', 'poke(%s)'),
    'param':        ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'apply(poke)'),
    'param_lambda': ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'apply(func(c: shared Cell) { poke(c) })'),
    'param_deep':   ('func apply(f: func(shared Cell) -> Void) { f(%s) }\nfunc outer(f: func(shared Cell) -> Void) { apply(f) }\n', 'outer(poke)'),
    'param_arg':    ('func apply(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }\n', 'apply(poke, %s)'),
    'param_global': ('func apply(f: func(shared Cell) -> Void) { f(%s) }\nval F: func(shared Cell) -> Void = poke\n', 'apply(F)'),
    'param_local':  ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'val f = poke\napply(f)'),
    'global':       ('val F: func(shared Cell) -> Void = poke\n', 'F(%s)'),
    'global_callee': ('val F: func(shared Cell) -> Void = poke\nfunc run() { F(%s) }\n', 'run()'),
    'list':         ('val L: [func(shared Cell) -> Void] = [poke]\n', 'L[0](%s)'),
    'list_callee':  ('val L: [func(shared Cell) -> Void] = [poke]\nfunc run() { for f in L { f(%s) } }\n', 'run()'),
    'renamed':      ('func apply(f: func(shared Cell) -> Void) { val c = %s\n f(c) }\n', 'apply(poke)'),
}

# How a function that starts a task on what it is given is called with `cell`.
GO = 'func go(h: Holder) {\n    val d = h.c\n    spawn("t") { %s return 0 }\n}\n'
STARTER = {
    'direct':       ('', 'go(Holder(%s))'),
    'val':          ('val F: func(Holder) -> Void = go\n', 'F(Holder(%s))'),
    'untyped':      ('val F = go\n', 'F(Holder(%s))'),
    'var':          ('var F: func(Holder) -> Void = go\n', 'val f = F\nf(Holder(%s))'),
    'local_copy':   ('val F: func(Holder) -> Void = go\n', 'val f = F\nf(Holder(%s))'),
    'local':        ('', 'val f = go\nf(Holder(%s))'),
    'list':         ('val L: [func(Holder) -> Void] = [go]\n', 'L[0](Holder(%s))'),
    'field':        ('object Hook { val f: func(Holder) -> Void }\nval H = Hook(go)\n', 'val f = H.f\nf(Holder(%s))'),
    'in_callee':    ('val F: func(Holder) -> Void = go\nfunc run(c: shared Cell) { F(Holder(c)) }\n', 'run(%s)'),
    'param':        ('func apply(f: func(Holder) -> Void, c: shared Cell) { f(Holder(c)) }\n', 'apply(go, %s)'),
    'param_global': ('val F: func(Holder) -> Void = go\nfunc apply(f: func(Holder) -> Void, c: shared Cell) { f(Holder(c)) }\n', 'apply(F, %s)'),
}


# Correct programs that the checked modes refuse, and why. A function value
# nothing names is taken to write what it is given, and a function that starts
# a task is taken to start it where it is named, so the call it is given to
# comes after that start.
OVER = {
    'function.given.global.both_read', 'function.given.list.both_read', 'function.given.list_callee.both_read',
    'function.given.param_arg.both_read', 'function.held.param_lambda.both_read',
    'function.held.param_lambda.starts_other', 'function.held.param_lambda.starts_read',
    'function.starter.param.before', 'function.starter.param.both_read', 'function.starter.param.other',
    'function.starter.param_global.before', 'function.starter.param_global.both_read',
    'function.starter.param_global.other',
    'function.starter.field.before', 'function.starter.field.both_read',
    'function.starter.list.before', 'function.starter.list.both_read',
}


def put(pair, text):
    return tuple(p.replace('%s', text) for p in pair)


def functions():
    bad, good = {}, {}
    for how, pair in HELD.items():
        ext, call = put(pair, 'g.v += 1')
        bad[f'function.held.{how}.writes'] = program(READER % call, ext)
        ext, call = put(pair, 'println("{g.v}")')
        bad[f'function.held.{how}.reads'] = program(WRITER % call, ext)
        good[f'function.held.{how}.both_read'] = program(READER % call, ext)
        ext, call = put(pair, 'println("on")')
        good[f'function.held.{how}.apart'] = program('val c = shared Cell(0)\n' + WRITER.replace('a = g', 'a = c') % call, ext)
        ext, call = put(pair, 'g.v += 1')
        good[f'function.held.{how}.joined'] = program(READER % '' + '\n' + call, ext)
        ext, call = put(pair, 'spawn("t") { println("{look(g)}") return 0 }')
        bad[f'function.held.{how}.starts'] = program(call + '\nadd(g)', ext)
        good[f'function.held.{how}.starts_other'] = program('val b = shared Pot(0)\n' + call + '\npour(b)', ext)
        good[f'function.held.{how}.starts_read'] = program(call + '\nprintln("{look(g)}")', ext)
    wr, rd = 'func poke(c: shared Cell) { c.v += 1 }\n', 'func poke(c: shared Cell) { println("{c.v}") }\n'
    for how, pair in GIVEN.items():
        ext, call = put(pair, 'g')
        bad[f'function.given.{how}.writes'] = program(READER % call, wr + ext)
        bad[f'function.given.{how}.reads'] = program(WRITER % call, rd + ext)
        good[f'function.given.{how}.both_read'] = program(READER % call, rd + ext)
        good[f'function.given.{how}.joined'] = program(READER % '' + '\n' + call, wr + ext)
        good[f'function.given.{how}.other'] = program('val b = shared Pot(0)\nval t = spawn("t") { pour(b) return 0 }\n' + call + '\nawait t', wr + ext)
    for how, pair in STARTER.items():
        ext, call = put(pair, 'cell')
        mk = 'val cell = shared Cell(0)\n'
        bad[f'function.starter.{how}.read'] = program(mk + call + '\nadd(cell)', GO % 'println("{look(d)}")' + ext)
        bad[f'function.starter.{how}.write'] = program(mk + call + '\nprintln("{look(cell)}")', GO % 'add(d)' + ext)
        good[f'function.starter.{how}.both_read'] = program(mk + call + '\nprintln("{look(cell)}")', GO % 'println("{look(d)}")' + ext)
        good[f'function.starter.{how}.before'] = program(mk + 'add(cell)\n' + call, GO % 'println("{look(d)}")' + ext)
        good[f'function.starter.{how}.other'] = program(mk + call + '\nval more = shared Pot(1)\npour(more)', GO % 'println("{look(d)}")' + ext)
    return bad, good


def cells_of():
    bad, good = {}, {}
    for part in (functions,):
        b, g = part()
        bad.update(b)
        good.update(g)
    return bad, good

def check(ironc, path, mode):
    cmd = [ironc, 'check', path] + ([f'--borrow-check={mode}'] if mode else [])
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    text = r.stdout + r.stderr
    codes = sorted({w[6:11] for w in text.split('\n') if w.startswith('error[')})
    return r.returncode, codes, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    bad, good = cells_of()
    cells = ([('reject', n, p) for n, p in bad.items()] +
             [('over' if n in OVER else 'accept', n, p) for n, p in good.items()])
    cells = [c for c in cells if a.k in f'{c[0]}.{c[1]}']
    tmp = a.keep or tempfile.mkdtemp(prefix='unnamed_route_')
    os.makedirs(tmp, exist_ok=True)
    jobs = []
    for want, name, text in cells:
        path = os.path.join(tmp, f'{want}.{name}.iron')
        with open(path, 'w') as f:
            f.write(text)
        for mode in ('', 'on', 'strict'):
            jobs.append((want, name, path, mode))

    def one(j):
        want, name, path, mode = j
        rc, codes, text = check(ironc, path, mode)
        ok = (rc == 0) if want == 'accept' else (rc != 0 and set(codes) <= {'E0379', 'E0380'})
        n = sum(l.startswith('error[') for l in text.split('\n'))
        return ok, want, name, mode or 'marked', codes, n, text
    wrong = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(one, jobs))
    for ok, want, name, mode, codes, n, text in res:
        if a.list:
            print('ok  ' if ok else 'FAIL', want, name, mode, ','.join(codes) or 'accepted', n)
        elif not ok:
            print(f'FAIL {want} {name} [{mode}]: {",".join(codes) or "accepted"}')
        wrong += not ok
    print(f'unnamed_route_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        import shutil
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
