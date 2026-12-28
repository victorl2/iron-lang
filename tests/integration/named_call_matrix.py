#!/usr/bin/env python3
"""`T.m(x, a)` is held to what `x.m(a)` is held to (#3635, #3639).

    named_call_matrix.py IRONC [--jobs N]

Each case is one program with a call, written on the value and through the
name of its type. The two must get the same error codes, in the function
marked `//iron:borrow` with the checker off, under --borrow-check=on and
under strict: the code of the case when it breaks a rule, none when it is a
correct neighbour. ALWAYS lists the ones that are errors of every build: they
are also checked without the mark and with the checker off.
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Gain {
    var level: Int
    init() { self.level = 1 }
}
interface Keeper {
    func keep(cb: func() -> Void)
    func forward(cb: func() -> Void) { self.keep(cb) }
}
object Store impl Keeper {
    var f: func() -> Void
    var q: ?*Gain
    init(f: func() -> Void) {
        self.f = f
        self.q = null
    }
    func keep(cb: func() -> Void) { self.f = cb }
    func keep_as[T](cb: func() -> Void, v: T) { self.f = cb }
    func point(g: *Gain) { self.q = g }
    func made(cb: func() -> Void) -> Store { return Store(cb) }
    readonly func ran(cb: func() -> Void) -> Int {
        cb()
        return 1
    }
}
object Desk {
    var s: Store
    init(s: Store) { self.s = s }
}
object Bag {
    var xs: [Int]
    init() { self.xs = [41, 42] }
    func grow(v: View[Int]) -> Int {
        for i in range(100) { self.xs.push(i) }
        return v[0]
    }
    func add(k: Int) { self.xs.push(k) }
    readonly func first(v: View[Int]) -> Int { return v[0] + self.xs.len() }
    readonly func after(f: func() -> Void) -> Int {
        f()
        return self.xs[0]
    }
}
object Note {
    var text: String
    init(text: String) { self.text = text }
    func show(n: Int) { println("{self.text} {n}") }
}
func nothing() -> Void { println("none") }
func clear(var o: Note?) -> Int {
    o = null
    return 1
}
func one(o: Note?) -> Int { return 1 }
'''


def install(param, call, make, run, own=''):
    """A function that gives `call` a closure over a pointer to its local."""
    return (f'//iron:borrow\nfunc install(var store: {param}) {{\n{own}    var gain = Gain()\n'
            f'    val g: *Gain = gain\n    {call}\n}}\n'
            f'func main() {{\n    var store = {make}\n    install(store)\n    {run}\n}}\n')


def body(*lines):
    return '//iron:borrow\nfunc main() {\n' + ''.join(f'    {x}\n' for x in lines) + '}\n'


CB = 'func() { println("{g.level}") }'
S, RUN = 'Store(nothing)', 'store.f()'
BAG = 'var bag = Bag()'
NOTE = 'var o: Note? = Note("a")'

# name: (code or None, program with CALL, the call on the value, the call through the type)
CASES = {
    'closure_kept': ('E0376', install('Store', 'CALL', S, RUN), f'store.keep({CB})', f'Store.keep(store, {CB})'),
    'closure_kept_by_generic_method': ('E0376', install('Store', 'CALL', S, RUN), f'store.keep_as({CB}, 1)',
                                       f'Store.keep_as(store, {CB}, 1)'),
    'closure_kept_by_inherited_method': ('E0376', install('Store', 'CALL', S, RUN), f'store.forward({CB})',
                                         f'Store.forward(store, {CB})'),
    'closure_kept_in_field': ('E0376', install('Desk', 'CALL', f'Desk({S})', 'store.s.f()'),
                              f'store.s.keep({CB})', f'Store.keep(store.s, {CB})'),
    'closure_kept_in_element': ('E0376', install('[Store]', 'CALL', f'[{S}]', 'store[0].f()'),
                                f'store[0].keep({CB})', f'Store.keep(store[0], {CB})'),
    'closure_kept_in_result': ('E0376', install('Store', 'store = CALL', S, RUN), f'store.made({CB})',
                               f'Store.made(store, {CB})'),
    'closure_variable_kept': ('E0376', install('Store', f'val f = {CB}\n    CALL', S, RUN), 'store.keep(f)',
                              'Store.keep(store, f)'),
    'pointer_kept': ('E0376', install('Store', 'CALL', S, 'println("{store.q == null}")'), 'store.point(g)',
                     'Store.point(store, g)'),
    'closure_of_task': ('E0379', body('var n = 0', f'var store = {S}', 'val t = spawn("t") {',
                                      '    CALL', '}', 'store.f = nothing', 'await t'),
                        'store.keep(nothing)', 'Store.keep(store, nothing)'),
    'list_grown_in_loop': ('E0377', body(BAG, 'for x in bag.xs { CALL }'), 'bag.add(x)', 'Bag.add(bag, x)'),
    'view_of_grown_list': ('E0370', body(BAG, 'println("{CALL}")'), 'bag.grow(bag.xs.view())',
                           'Bag.grow(bag, bag.xs.view())'),
    'view_used_after_growth': ('E0370', body(BAG, 'val v = bag.xs.view()', 'CALL', 'println("{v[0]}")'),
                               'bag.add(1)', 'Bag.add(bag, 1)'),
    'tested_value_ended': ('E0377', body(NOTE, 'if o != null { CALL }'), 'o.show(clear(o))',
                           'Note.show(o, clear(o))'),
    'receiver_changed_under_method': ('E0377', body(BAG, 'println("{CALL}")'),
                                      'bag.after(func() { bag.xs.clear() })', 'Bag.after(bag, func() { bag.xs.clear() })'),
    # the neighbours
    'closure_run_only': (None, install('Store', 'println("{CALL}")', S, RUN), f'store.ran({CB})',
                         f'Store.ran(store, {CB})'),
    'closure_of_nothing_kept': (None, install('Store', 'CALL\n    println("{g.level}")', S, RUN),
                                'store.keep(nothing)', 'Store.keep(store, nothing)'),
    'closure_kept_by_local': (None, install('Store', f'var own = {S}\n    CALL\n    own.f()', S, RUN),
                              f'own.keep({CB})', f'Store.keep(own, {CB})'),
    'closure_of_a_copy_kept': (None, install('Store', 'val level = g.level\n    CALL', S, RUN),
                               'store.keep(func() { println("{level}") })',
                               'Store.keep(store, func() { println("{level}") })'),
    'other_list_grown_in_loop': (None, body(BAG, 'var other = Bag()', 'for x in bag.xs { CALL }',
                                            'println("{other.xs.len()}")'), 'other.add(x)', 'Bag.add(other, x)'),
    'view_of_other_list': (None, body(BAG, 'var other = Bag()', 'println("{CALL}")'), 'other.grow(bag.xs.view())',
                           'Bag.grow(other, bag.xs.view())'),
    'other_changed_under_method': (None, body(BAG, 'var other = Bag()', 'println("{CALL}")', 'println("{other.xs.len()}")'),
                                   'bag.after(func() { other.xs.clear() })',
                                   'Bag.after(bag, func() { other.xs.clear() })'),
    'view_read_only': (None, body(BAG, 'println("{CALL}")'), 'bag.first(bag.xs.view())',
                       'Bag.first(bag, bag.xs.view())'),
    'view_used_before_growth': (None, body(BAG, 'val v = bag.xs.view()', 'println("{v[0]}")', 'CALL',
                                           'println("{bag.xs.len()}")'), 'bag.add(1)', 'Bag.add(bag, 1)'),
    'tested_value_read': (None, body(NOTE, 'if o != null { CALL }'), 'o.show(one(o))', 'Note.show(o, one(o))'),
}
ALWAYS = ('view_of_grown_list', 'view_used_after_growth', 'tested_value_ended')


def codes(tool, path, mode):
    r = subprocess.run([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, path], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=600)
    text = r.stdout.decode('utf-8', 'replace')
    found = sorted(re.findall(r'^error\[(E\d+)\]', text, re.M))
    if r.returncode not in (0, 1) or bool(found) != (r.returncode == 1):
        return [f'exit {r.returncode}: {text[-300:]}']
    return found


def one(tool, work, name, case):
    want, text, on_value, by_type = case
    bad = []
    for form, call in (('value', on_value), ('type', by_type)):
        for marked in (True, False):
            if not marked and name not in ALWAYS and want:
                continue
            path = os.path.join(work, f'{name}_{form}_{marked}.iron')
            src = HEAD + text.replace('CALL', call)
            with open(path, 'w', encoding='utf-8') as f:
                f.write(src if marked else src.replace('//iron:borrow\n', ''))
            for mode in ('off', 'on', 'strict') if marked else ('off',):
                got = codes(tool, path, mode)
                if sorted(set(got)) != ([want] if want else []):
                    bad.append(f'{name}: `{call}` ({mode}{"" if marked else ", not marked"}): '
                               f'{got or "accepted"}, expected {want or "no error"}')
    return bad


def main(argv):
    tool = os.path.abspath(argv[1])
    jobs = int(argv[argv.index('--jobs') + 1]) if '--jobs' in argv else 2
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(jobs) as pool:
        bad = [b for r in pool.map(lambda c: one(tool, work, *c), CASES.items()) for b in r]
    print('\n'.join(bad))
    if bad:
        print(f'named_call_matrix FAILED: {len(bad)}')
        return 1
    print(f'named_call_matrix OK ({len(CASES)} calls, both forms, three modes)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
