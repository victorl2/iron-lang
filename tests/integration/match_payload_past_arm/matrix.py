#!/usr/bin/env python3
"""A view of the payload of a `match`, kept past the arm (#3089).

An arm that reads the payload of its subject in place holds the subject for
as long as it runs. A view of the payload that is kept in a variable around
the `match` outlives that: what a function changes the subject after the arm
(one it was given, or itself through a second name of the subject) freed what
the view read, and a build without the checker accepted it. The function says it to its
callers now, as it does for a view of a list with a name, and the call that
gives the change is E0377 on every build.

Each cell is a subject, by where the change and the read are, by how the view
is made and read. It is written twice, with a function that changes the
subject and with one that does not.

  reject  E0377 alone with the checker off, with `--borrow-check=on` and with
          `strict`; built with `--no-borrow-check` it makes an invalid read
          under valgrind or is stopped at a pin
  accept  a check with the checker off accepts it, and the build runs to its end or is
          stopped at a pin, with no invalid read
  coarse  rejected, though this program reads no freed memory: elements at
          two positions are not told apart

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]

--stride N builds and runs every Nth program and checks the verdicts of all.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Tag {
    val names: [String]
    val k: Int
}
enum Msg { Items([String]), Obj(Tag), Two(Int, [String]), Empty }
object Holder {
    var state: Msg
    init(m: Msg) { self.state = m.copy() }
    func run(f: func() -> Void) {
        var keep = ys.view()
        match self.state {
            Msg.Items(q) -> { keep = q.view() }
            else -> {}
        }
        f()
        println(keep[0])
    }
}
nocopy object Own {
    var state: Msg
    init(m: Msg) { self.state = m.copy() }
}
func items() -> Msg { return Msg.Items([name(5), name(55)]) }
var ys: [String] = [name(3), name(4)]
var gm: Msg = items()
var gobj: Msg = Msg.Obj(Tag([name(6), name(66)], 1))
var gms: [Msg] = [items()]
var gb: Holder = Holder(items())
var gtwo: Msg = Msg.Two(7, [name(8), name(88)])
var gown: Own = Own(items())
func quiet() { println("quiet") }
func first(v: View[String]) -> View[String] { return v.slice(0, 1) }
func show(v: View[String], f: func() -> Void) {
    f()
    println(v[0])
}
func one(s: String) { println(s) }
func runs(f: func() -> Void) { f() }
'''

LIST = ('Msg.Items(q)', 'q.view()')
# name: (the subject, the parameter it is, what the call gives for it, the
#        change, the pattern and the view)
SUBJECTS = {
    'global': ('gm', '', '', 'gm = Msg.Empty', LIST),
    'object_in_payload': ('gobj', '', '', 'gobj = Msg.Empty', ('Msg.Obj(q)', 'q.names.view()')),
    'element_list_replaced': ('gms[0]', '', '', 'gms = []', LIST),
    'element_assigned': ('gms[0]', '', '', 'gms[0] = Msg.Empty', LIST),
    'element_popped': ('gms[0]', '', '', 'val gone = gms.pop()\n    println("popped")', LIST),
    'field': ('gb.state', '', '', 'gb.state = Msg.Empty', LIST),
    'field_object_replaced': ('gb.state', '', '', 'gb = Holder(Msg.Empty)', LIST),
    'var_parameter': ('p', 'var p: Msg, ', 'gm, ', 'gm = Msg.Empty', LIST),
    'field_of_var_parameter': ('p.state', 'var p: Holder, ', 'gb, ', 'gb.state = Msg.Empty', LIST),
    'element_of_var_parameter': ('p[0]', 'var p: [Msg], ', 'gms, ', 'gms = []', LIST),
    'nocopy_parameter': ('p.state', 'p: Own, ', 'gown, ', 'gown.state = Msg.Empty', LIST),
    'element_of_lent_list': ('p[0]', 'p: [Msg], ', 'gms, ', 'gms[0] = Msg.Empty', LIST),
}
# The call keeps what it lends: accepted whatever the function does.
KEPT = {
    'lent_value': ('p', 'p: Msg, ', 'gm, ', 'gm = Msg.Empty', LIST),
    'lent_list': ('p[0]', 'p: [Msg], ', 'gms, ', 'gms = []', LIST),
}
VIEWS = {'whole': '%s', 'slice': '%s.slice(0, 1)', 'result': 'first(%s)'}
READS = {
    'index': 'println(keep[0])',
    'loop': 'for s in keep { println(s) }',
    'argument': 'one(keep[0])',
}


def shapes(subject, pattern, view, read):
    """name -> (the statements after `keep` is declared, the verdict)"""
    def arm(rest=''):
        return (f'match {subject} {{\n        {pattern} -> {{\n            keep = {view}\n'
                f'            {rest}\n        }}\n        else -> {{}}\n    }}\n    ')
    before = (f'match {subject} {{\n        {pattern} -> {{\n            if i == 1 {{ BODY }}\n'
              f'            keep = {view}\n        }}\n        else -> {{}}\n    }}\n')
    return {
        'after': (arm() + 'f()\n    ' + read, 'reject'),
        'changed_in_arm': (arm('f()') + read, 'reject'),
        'function_runs_it': (arm() + 'runs(f)\n    ' + read, 'reject'),
        'lambda_runs_it': (arm() + 'runs(func() { f() })\n    ' + read, 'reject'),
        'callee_reads_it': (arm() + 'show(keep, f)', 'reject'),
        'next_round': ('for i in range(2) {\n    if i == 1 {\n        f()\n        ' + read +
                       '\n    }\n    ' + arm() + '}', 'reject'),
        'deferred_read': ('defer one(keep[0])\n    ' + arm() + 'f()', 'reject'),
        'read_in_arm': (arm('f()\n            ' + read), 'accept'),
        'callee_reads_in_arm': (arm(f'show(keep, f)\n            show({view}, f)'), 'accept'),
        'read_before': (arm() + read + '\n    f()', 'accept'),
        'given_another': (arm() + 'f()\n    keep = ys.view()\n    ' + read, 'accept'),
        # The same subject, not changed in between, is held again.
        'held_again': ('for i in range(2) {\n    ' +
                       before.replace('BODY', 'f()\n            ' + read) + '    }',
                       'reject' if '[' in subject else 'accept'),
    }


def program(params, gives, change, body, call):
    return HEAD + f'''func wipe() {{
    {change}
}}
func go({params}f: func() -> Void) {{
    var keep = ys.view()
    {body}
}}
func main() {{
    {call or f"go({gives}GIVEN)"}
    println("done")
}}
'''


def cells():
    def of(name, table, view, read, only=None):
        subject, params, gives, change, (pattern, made) = table[name]
        for shape, (body, want) in shapes(subject, pattern, VIEWS[view] % made, READS[read]).items():
            if only and shape not in only:
                continue
            if table is KEPT:
                want = 'accept'
            elif name == 'element_of_lent_list' and shape == 'held_again':
                want = 'coarse'
            elif name == 'element_assigned' and shape == 'held_again':
                want = 'coarse'
            text = program(params, gives, change, body, None)
            yield f'{name}-{shape}-{view}-{read}', want, text.replace('GIVEN', 'wipe')
            yield f'{name}-{shape}-{view}-{read}-quiet', 'accept', text.replace('GIVEN', 'quiet')

    for name in SUBJECTS:
        yield from of(name, SUBJECTS, 'whole', 'index')
    for name in KEPT:
        yield from of(name, KEPT, 'whole', 'index')
    for view in VIEWS:
        for read in READS:
            if (view, read) != ('whole', 'index'):
                yield from of('global', SUBJECTS, view, read, ('after', 'read_in_arm'))

    # The change is the function's own, under a second name of the subject.
    two = arm_of('a') + 'b = Msg.Empty\n    println(keep[0])'
    for given, want in (('gm, gm', 'reject'), ('gm, gobj', 'accept')):
        yield (f'two_var_parameters-{"one" if want == "reject" else "two"}_variables', want,
               program('var a: Msg, var b: Msg, ', '', 'gm = Msg.Empty', two, f'go({given}, quiet)'))
    own = arm_of('a') + 'gm = Msg.Empty\n    println(keep[0])'
    for given, want in (('gm', 'reject'), ('gobj', 'accept')):
        yield (f'var_parameter_and_global-{given}', want,
               program('var a: Msg, ', '', 'gm = Msg.Empty', own, f'go({given}, quiet)'))
    # A method, and a chain of two functions.
    for given, want in (('wipe', 'reject'), ('quiet', 'accept')):
        yield (f'method_of_receiver-{given}', want,
               program('', '', 'gb.state = Msg.Empty', 'println(keep[0])\n    f()', f'gb.run({given})'))
        yield (f'handed_on-{given}', want,
               program('var a: Msg, ', '', 'gm = Msg.Empty', arm_of('a') + 'f()\n    println(keep[0])',
                       f'hop(gm, {given})') +
               'func hop(var m: Msg, g: func() -> Void) { go(m, g) }\n')
        # A view of a part of an element of the kept view.
        yield (f'part_of_kept_view-{given}', want,
               program('', '', 'gm = Msg.Empty',
                       arm_of('gm') + 'val b = keep[0].bytes()\n    f()\n    println("{b[0]}")',
                       f'go({given})'))
    yield ('part_of_kept_view-in_arm', 'accept',
           program('', '', 'gm = Msg.Empty',
                   arm_of('gm', 'val b = keep[0].bytes()\n            f()\n            println("{b[0]}")'),
                   'go(wipe)'))
    # A second match on the subject holds it again, one on another does not.
    for other, want in (('gm', 'accept'), ('gb.state', 'reject')):
        yield (f'second_match_on-{other}', want,
               program('', '', 'gm = Msg.Empty',
                       arm_of('gm') + f'match {other} {{\n        Msg.Items(r) -> {{\n            f()\n'
                       '            println("{r.len()}")\n            println(keep[0])\n        }\n'
                       '        else -> {}\n    }', 'go(wipe)'))
    yield ('second_match_on-read_after', 'reject',
           program('', '', 'gm = Msg.Empty',
                   arm_of('gm') + 'match gm {\n        Msg.Items(r) -> {\n            f()\n'
                   '            println("{r.len()}")\n        }\n        else -> {}\n    }\n'
                   '    println(keep[0])', 'go(wipe)'))
    # An arm that binds nothing it reads in place holds nothing.
    for second, read, want in (('n, _', 'n', 'reject'), ('n, r', 'n} {r.len()', 'accept')):
        yield (f'second_match_binds-{"list" if want == "accept" else "number"}', want,
               program('', '', 'gtwo = Msg.Empty',
                       'match gtwo {\n        Msg.Two(_, q) -> { keep = q.view() }\n        else -> {}\n    }\n'
                       f'    match gtwo {{\n        Msg.Two({second}) -> {{\n            f()\n'
                       f'            println("{{{read}}}")\n            println(keep[0])\n        }}\n'
                       '        else -> {}\n    }', 'go(wipe)'))
    # A change of another variable of the type.
    yield ('other_variable', 'accept',
           program('', '', 'gobj = Msg.Empty', arm_of('gm') + 'f()\n    println(keep[0])', 'go(wipe)'))
    # The list of the subject grows: the payload lies in its own buffer.
    yield ('list_grows', 'accept',
           program('', '', 'for i in range(40) { gms.push(items()) }',
                   arm_of('gms[0]') + 'f()\n    println(keep[0])', 'go(wipe)'))


def arm_of(subject, rest=''):
    return (f'match {subject} {{\n        Msg.Items(q) -> {{\n            keep = q.view()\n'
            f'            {rest}\n        }}\n        else -> {{}}\n    }}\n    ')


def run(args, cwd=None, timeout=120):
    r = subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout + r.stderr


def check(ironc, work, name, want, text, runs):
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    modes = [['--borrow-check=off']] if want == 'accept' else [['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']]
    for mode in modes:
        rc, out = run([ironc, 'check', path] + mode)
        codes = set(re.findall(r'error\[(E\d+)\]', out))
        if want == 'accept':
            if rc != 0 or codes:
                return f'{name}: rejected\n{out}'
        elif codes != {'E0377'}:
            return f'{name}: want E0377 alone ({mode or "default"}), got {sorted(codes) or "accepted"}\n{out}'
    if not runs:
        return None
    binary = os.path.join(work, name + '.bin')
    flag = [] if want == 'accept' else ['--no-borrow-check']
    rc, out = run([ironc, 'build', '--borrow-check=off'] + flag + [path, '-o', binary], cwd=work)
    if rc != 0:
        return f'{name}: does not build\n{out}'
    rc, out = run(['valgrind', '-q', '--error-exitcode=77', binary], cwd=work)
    os.remove(binary)
    invalid = re.search(r'Invalid (read|write)', out)
    stopped = rc in (134, -6) and not invalid
    if want == 'reject' and not invalid and not stopped:
        return f'{name}: rejected, and it runs clean (exit {rc})\n{out}'
    if want == 'accept' and (invalid or not (stopped or rc == 0)):
        return f'{name}: accepted, and it fails (exit {rc})\n{out}'
    if want == 'coarse' and invalid:
        return f'{name}: reads freed memory: say `reject`\n{out}'
    return None


def main():
    args = sys.argv[1:]
    def option(flag, default):
        if flag not in args:
            return default
        at = args.index(flag)
        value = args[at + 1]
        del args[at:at + 2]
        return value
    jobs, stride = int(option('-j', 2)), int(option('--stride', 1))
    only = option('--only', '')
    listing = '--list' in args
    if listing:
        args.remove('--list')
    all_cells = [c for c in cells() if only in c[0]]
    if listing:
        for name, want, _ in all_cells:
            print(want, name)
        return
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not shutil.which('valgrind'):
        print('match_payload_past_arm SKIPPED (no valgrind)')
        return
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(jobs) as pool:
        found = list(pool.map(lambda ic: check(ironc, work, *ic[1], ic[0] % stride == 0),
                              enumerate(all_cells)))
    failed = [f for f in found if f]
    for f in failed:
        print('FAIL', f)
    if failed:
        sys.exit(f'match_payload_past_arm: {len(failed)} of {len(all_cells)} cells failed')
    counts = {w: sum(c[1] == w for c in all_cells) for w in ('reject', 'accept', 'coarse')}
    shutil.rmtree(work, ignore_errors=True)
    print(f'match_payload_past_arm OK ({len(all_cells)} programs: {counts})')


main()
