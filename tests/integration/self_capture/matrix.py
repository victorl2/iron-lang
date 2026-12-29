#!/usr/bin/env python3
"""The `self` of a method in a closure or a task (#2594).

A method that may change its object works on the caller's storage, and a
closure or a task that names `self` holds the address of it. The object can
end (a local of the caller) or move (an element of a list that grows) once
the call has returned. Such a capture was accepted from everywhere, and the
closure then read freed memory.

This writes one program for every combination of

  method  what `self` is captured in (METHODS below): a method, one of an
          object with a type parameter, of a `nocopy` object, of a
          `patch object`, one called on an interface value, a default method
          of an interface, an `init`, a `drop` block
  way     what becomes of the closure or the task (STAYS and LEAVES below)

and holds each to this:

  - a way of STAYS is over before the method returns: every mode accepts it
    (CHECKED names two other errors of the checked modes), and the program runs to its end without a memory error or a leak;
  - a way of LEAVES may outlive the call: every mode reports E0271 where
    `self` is captured.

A default method of an interface that keeps a closure over `self` is one
more program of LEAVES, and two do what the help of the error says.

Usage: matrix.py IRONC WORK_DIR [-j N] [--only SUBSTRING] [--expect-freed]
--expect-freed is for a compiler from before the change: it passes when at
least one program of LEAVES reads freed memory, and prints how many.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''var kept: [func() -> Int] = []
var last: func() -> Int = func() -> Int { return 0 }
object Holder { val f: func() -> Int }
func apply(f: func() -> Int) -> Int { return f() }
func relay(f: func() -> Int) -> Int { return apply(f) }
func keep(f: func() -> Int) { kept.push(f) }
func hand_on(f: func() -> Int) { keep(f) }
object Node { val size: Int }
func arena_for(a: Arena, f: func() -> Int) -> Arena { keep(f)
  return a }
func in_arena(f: func() -> Int) -> Int { val a = Arena(1024)
  val node = heap(in: arena_for(a, f)) Node(3)
  return node.size }
'''
# The closure: it reads the String `self` owns.
READ = 'func() -> Int { return self.name.len() }'
WRITE = 'func() -> Int { self.n = self.n + 1\n return self.n }'

STAYS = {
    'called': f'val f = {READ}\n self.n = f() + f()',
    'writes': f'val f = {WRITE}\n self.n = f() + f()',
    'called_where_written': f'self.n = ({READ})()',
    'called_in_branches': f'val f = {READ}\n if self.n > 3 {{ self.n = f() }}\n for i in range(2) {{ self.n = self.n + f() }}',
    'given_to_caller': f'self.n = apply({READ})',
    'bound_and_given': f'val f = {READ}\n self.n = relay(f)',
    'var_assigned_again': f'var f = {READ}\n f = {WRITE}\n self.n = f()',
    'calls_itself': 'var f = func(k: Int) -> Int { return 0 }\n f = func(k: Int) -> Int { if k == 0 { return self.n }\n return f(k - 1) + 1 }\n self.n = f(3)',
    'called_by_second': f'val f = {READ}\n val g = func() -> Int {{ return f() }}\n self.n = g()',
    'bound_in_second': f'val g = func() -> Int {{ val f = {READ}\n return f() }}\n self.n = g()',
    'given_to_local_lambda': f'val f = {READ}\n val r = func(h: func() -> Int) -> Int {{ return h() }}\n self.n = r(f)',
    'written_for_local_lambda': f'val r = func(h: func() -> Int) -> Int {{ return h() }}\n self.n = r({READ})',
    'list_map': 'self.n = [1, 2].map(func(x) -> Int { return x + self.n }).sum()',
    'deferred': f'val f = {WRITE}\n defer f()',
    'task_awaited': 'val t = spawn("a") { return self.name.len() }\n self.n = await t',
    'task_calls_closure': f'val f = {READ}\n val t = spawn("a") {{ return f() }}\n self.n = await t',
    'parallel_for': 'for i in range(4) parallel { val x = self.n + i }',
}
LEAVES = {
    'pushed': f'kept.push({READ})',
    'pushed_bound': f'val f = {READ}\n kept.push(f)',
    'writes': f'kept.push({WRITE})',
    'given_to_keeper': f'keep({READ})',
    'bound_to_keeper': f'val f = {READ}\n hand_on(f)',
    'arena_argument': f'val f = {READ}\n val a = Arena(1024)\n val node = heap(in: arena_for(a, f)) Node(3)\n self.n = node.size',
    'kept_by_arena_argument': f'self.n = in_arena({READ})',
    'second_name': f'val f = {READ}\n val g = f\n kept.push(g)',
    'in_object': f'val b = Holder({READ})\n kept.push(b.f)',
    'in_list': f'kept = [{READ}]',
    'global': f'last = {READ}',
    'called_by_kept': f'val f = {READ}\n kept.push(func() -> Int {{ return f() }})',
    'written_in_kept': f'kept.push(func() -> Int {{ val f = {READ}\n return f() }})',
    'returned_by_lambda': f'val m = func() -> func() -> Int {{ return {READ} }}\n kept.push(m())',
    'kept_by_local_lambda': f'val r = func(h: func() -> Int) {{ keep(h) }}\n r({READ})',
    'bound_to_local_lambda': f'val f = {READ}\n val r = func(h: func() -> Int) {{ keep(h) }}\n r(f)',
    'var_assigned': f'var f = func() -> Int {{ return 0 }}\n f = {READ}\n kept.push(f)',
    'var_captured_first': f'var f = func() -> Int {{ return 0 }}\n kept.push(func() -> Int {{ return f() }})\n f = {READ}',
    'in_match_arm': f'match self.n {{ 41 -> {{ kept.push({READ}) }}\n else -> {{ }} }}',
    'in_awaited_task': f'val t = spawn("a") {{ keep({READ})\n return 1 }}\n self.n = await t',
    'task_detached': 'spawn("d") { keep_len(self.name.len()) }',
    'task_not_always_awaited': 'val t = spawn("d") { return self.name.len() }\n if self.n > 0 { return }\n self.n = await t',
    'task_calls_closure': f'val f = {READ}\n spawn("d") {{ keep_len(f()) }}',
}
LEN = 'func keep_len(n: Int) { println("{n}") }\n'
FIELDS = '  var n: Int\n  var name: String\n'
INIT = '''  init() { self.n = 41
    self.name = "a name that is long enough for the heap" }
'''


def obj(head, extra, init=INIT):
    return f'{head} {{\n{FIELDS}{init}{extra}}}\n'


def method(body):
    return f'  func go() {{ {body} }}\n'


# method -> what the program declares, what run() does
METHODS = {
    'method': lambda b: (obj('object C', method(b)), 'var c = C()\n c.go()'),
    'element': lambda b: (obj('object C', method(b)),
                          'var cs = [C()]\n cs[0].go()\n for i in range(50) { cs.push(C()) }'),
    'generic': lambda b: (obj('object C[T]', method(b), INIT.replace('init() {', 'init(t: T) { self.t = t\n   ')
                              ).replace(FIELDS, FIELDS + '  var t: T\n'),
                          'var c = C[Int](1)\n c.go()'),
    'nocopy': lambda b: (obj('nocopy object C', method(b)), 'var c = C()\n c.go()'),
    'patch': lambda b: (obj('object C', '') + 'patch object C {\n' + method(b) + '}\n', 'var c = C()\n c.go()'),
    'interface_value': lambda b: ('interface I { func go() }\n' + obj('object C impl I', method(b)),
                                  'var c: I = C()\n c.go()'),
    'init': lambda b: (obj('object C', '', INIT.rstrip()[:-1] + '\n ' + b + ' }\n'), 'var c = C()\n if c.n < 0 { println("no") }'),
    'drop': lambda b: (obj('object C', '  drop { ' + b + ' }\n'), 'var c = C()\n if c.n < 0 { println("no") }'),
}
# A `return` is an error of its own in a drop block and an init, in the body
# of a task too.
SKIP = {('drop', w) for w in ('task_not_always_awaited', 'task_awaited', 'task_calls_closure', 'in_awaited_task')}
SKIP |= {('init', w) for _, w in SKIP}

# What the checked modes may say of a program of STAYS for another reason: a
# closure over a variable is not given to a task, and a drop block that calls
# a function value may change the list `kept` holds.
CHECKED = {'task_calls_closure': 'E0379', 'drop': 'E0377'}

MAIN = '''func noise() -> Int { var xs = [9, 9, 9, 9, 9, 9, 9, 9]
  for i in range(20) { xs.push(i) }
  return xs.len() }
func main() {
  run()
  println("{noise()}")
  val l = last
  println("{l()}")
  for i in range(kept.len()) { val f = kept[i]
    println("{f()}") }
  println("done")
}
'''

REWRITES = {
    'fields': PRELUDE + obj('object C', '''  func go() { val name = self.name
    kept.push(func() -> Int { return name.len() })
    val told = Channel[Int](1)
    spawn("d") { told.send(name.len()) }
    println("{told.recv()}") }
''') + 'func run() { var c = C()\n c.go() }\n' + MAIN,
    'shared': PRELUDE + obj('object C', '  func tick() { self.n = self.n + 1 }\n') + '''func later(c: shared C) {
  kept.push(func() -> Int { c.tick()
    return c.n + c.name.len() }) }
func run() { later(shared C()) }
''' + MAIN,
}

DEFAULT_METHOD = PRELUDE + '''interface I { func size() -> Int
  func go() { keep(func() -> Int { return self.size() }) } }
''' + obj('object C impl I', '  func size() -> Int { return self.name.len() }\n') + 'func run() { var c = C()\n c.go() }\n' + MAIN


def program(meth, body):
    decls, run = METHODS[meth](body)
    return PRELUDE + LEN + decls + 'func run() { ' + run + ' }\n' + MAIN


def sh(args, cwd=None, timeout=120):
    env = dict(os.environ, IRON_OFFLINE='1')
    try:
        p = subprocess.run(args, cwd=cwd, capture_output=True, text=True, errors='replace', timeout=timeout, env=env)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return 124, '', 'timeout'


def run_binary(ironc, path, valgrind):
    exe = path[:-5] + '.bin'
    rc, out, err = sh([ironc, 'build', '--borrow-check=off', path, '-o', exe])
    if rc:
        return None, 'does not build: ' + (out + err)[-400:]
    tool = ['valgrind', '-q', '--error-exitcode=97', '--leak-check=full',
            '--errors-for-leak-kinds=definite'] if valgrind else []
    rc, out, err = sh(tool + [exe])
    os.unlink(exe)
    return rc, out + err


OFF = ['--borrow-check=off']


def check_case(ironc, work, valgrind, name, source, leaves):
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(source)
    for flags in (OFF, ['--borrow-check=on'], ['--borrow-check=strict']):
        rc, out, err = sh([ironc, 'check', *flags, path])
        lines = [l for l in (out + err).splitlines() if l.startswith('error')]
        self_line = any(l.startswith("error[E0271]: capture of 'self' by a ") for l in lines)
        if leaves and not (rc == 1 and self_line):
            return f'{name}: rc={rc} {flags}, no E0271 for self: {lines[:3]}'
        if leaves and flags == OFF and len(lines) > (2 if 'local_lambda' in name or 'task_calls' in name else 1):
            return f'{name}: more than the one error: {lines}'
        other = [c for k, c in CHECKED.items() if flags != OFF and k in name]
        if not leaves and rc != 0 and not all(any(c in l for c in other) for l in lines):
            return f'{name}: rejected {flags}: {lines[:3]}'
    if leaves:
        return None
    rc, text = run_binary(ironc, path, valgrind)
    if rc != 0 or not re.search(r'^done$', text, re.M):
        return f'{name}: rc={rc} {text[-600:]}'
    return None


def main():
    args = sys.argv[1:]
    jobs, only, freed = 4, '', False
    pos = []
    while args:
        a = args.pop(0)
        if a == '-j':
            jobs = int(args.pop(0))
        elif a == '--only':
            only = args.pop(0)
        elif a == '--expect-freed':
            freed = True
        else:
            pos.append(a)
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    valgrind = shutil.which('valgrind') is not None
    cases = [(f'{m}-{group}-{w}', program(m, body), leaves)
             for m in METHODS for group, ways, leaves in (('stays', STAYS, False), ('leaves', LEAVES, True))
             for w, body in ways.items() if (m, w) not in SKIP]
    cases += [('rewrite-' + n, s, False) for n, s in REWRITES.items()]
    cases.append(('default-leaves-kept', DEFAULT_METHOD, True))
    cases = [c for c in cases if only in c[0]]
    if freed:
        def old(c):
            path = os.path.join(work, c[0] + '.iron')
            with open(path, 'w') as f:
                f.write(c[1])
            return run_binary(ironc, path, valgrind)[0] == 97
        with ThreadPoolExecutor(jobs) as ex:
            bad = sum(ex.map(old, [c for c in cases if c[2]]))
        print(f'{bad} of {sum(c[2] for c in cases)} programs read freed memory')
        return 0 if bad else 1
    with ThreadPoolExecutor(jobs) as ex:
        failures = [r for r in ex.map(lambda c: check_case(ironc, work, valgrind, *c), cases) if r]
    for f in failures:
        print('FAIL', f)
    print(f'self_capture_matrix {"FAILED" if failures else "OK"}: {len(cases)} programs, '
          f'{sum(c[2] for c in cases)} rejected, valgrind {"yes" if valgrind else "no"}')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
