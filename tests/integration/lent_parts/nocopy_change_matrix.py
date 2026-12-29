#!/usr/bin/env python3
"""A value that holds an object declared `nocopy` is lent as the bytes it
had at the call (#2420). This matrix is the ways of changing, replacing or
releasing that object where the caller keeps it while the call runs, by
the place the lent value is read from. One program per cell, built in the
unchecked mode and run under valgrind.

    nocopy_change_matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING]

A cell marked `stop` must stop the program (exit 134 with one of the
panics below, nothing read after a free): the callee would go on reading
an object the caller has changed, replaced or no longer has. A cell
marked `run` changes nothing in the lent value's `nocopy` objects (a plain
field, another value, an element added): it must end normally, the callee
must have read the value as it was at the call, and valgrind must be
clean. Found by probing after the first version of the change: the
methods of an array of fixed size or of a bounded vector (`set`,
`reverse`, `clear`), the list of the lent element cleared or replaced, a
store through a writable view, and a target whose index runs code.
"""
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STOPS = ('an object that is in use was changed',
         'a part of a value that is in use was released',
         'list changed while',
         'of an element that is in use',
         'an element left its bounded vector')

DECLS = '''nocopy object Conn {
    var v: Int
    init(n: Int) { self.v = n }
    func setv(i: Int) { self.v = i }
}
object H {
    var c: Conn
    var n: Int
    init(n: Int) { self.c = Conn(n)  self.n = n }
}
object W {
    var ca: [Conn; 2]
    var cb: [Conn; <=3]
    var ha: [H; 2]
    var hb: [H; <=3]
    var n: Int
    init(n: Int) {
        self.ca = [Conn(n), Conn(n)]
        self.cb = [Conn(n), Conn(n)]
        self.ha = [H(n), H(n)]
        self.hb = [H(n), H(n)]
        self.n = n
    }
}
object Reg {
    var hs: [H]
    init() { self.hs = [H(1), H(1), H(1)] }
}
var calls = 0
func last() -> Int {
    calls = calls + 1
    return 1
}
func sum_w(x: W) -> Int {
    return x.ca[0].v + x.ca[1].v + x.cb[0].v + x.cb[1].v + x.cb.len() + x.ha[0].c.v + x.ha[1].c.v +
           x.hb[0].c.v + x.hb[1].c.v + x.hb.len() + x.n
}
func use_w(x: W, f: func() -> Void) -> Int {
    f()
    return sum_w(x)
}
func use_h(x: H, f: func() -> Void) -> Int {
    f()
    return x.c.v + x.n
}
'''

# place: (declarations in main, the lent expression, the name the change
# uses for the value, the reader)
W_PLACES = {
    'variable': ('var w = W(1)', 'w', 'w'),
    'list_element': ('var ws: [W] = [W(1), W(1)]', 'ws[1]', 'ws[1]'),
    'field': ('var o = Outer()', 'o.w', 'o.w'),
}
# (Not an element of an array of fixed size: the lambda that changes a part
# of a captured one does not compile, #1768. H_PLACES has the array.)
OUTER = '''object Outer {
    var w: W
    var n: Int
    init() { self.w = W(1)  self.n = 1 }
}
'''
# change: (statements with @W@ for the lent value, expectation)
W_CHANGES = {
    'array_set': ('@W@.ca.set(1, Conn(5))', 'stop'),
    'array_set_unchecked': ('@W@.ca.set_unchecked(1, Conn(5))', 'stop'),
    'vector_set': ('@W@.cb.set(1, Conn(5))', 'stop'),
    'holder_array_set': ('@W@.ha.set(1, H(5))', 'stop'),
    'holder_vector_set': ('@W@.hb.set(1, H(5))', 'stop'),
    'vector_clear': ('@W@.cb.clear()', 'stop'),
    'holder_vector_clear': ('@W@.hb.clear()', 'stop'),
    'vector_pop': ('@W@.cb.pop()', 'stop'),
    'vector_remove': ('@W@.cb.remove(0)', 'stop'),
    'vector_insert': ('@W@.cb.insert(0, Conn(5))', 'stop'),
    'element_method': ('@W@.ca[0].setv(3)', 'stop'),
    'array_reversed': ('@W@.ca.reverse()', 'stop'),
    'vector_reversed': ('@W@.cb.reverse()', 'stop'),
    'holder_array_reversed': ('@W@.ha.reverse()', 'stop'),
    'element_assigned': ('@W@.ca[1] = Conn(5)', 'stop'),
    'element_assigned_index_runs': ('@W@.ca[last()] = Conn(5)', 'stop'),
    'holder_element_assigned_index_runs': ('@W@.ha[last()] = H(5)', 'stop'),
    'part_assigned_index_runs': ('@W@.ha[last()].c = Conn(5)', 'stop'),
    'view_element_assigned': ('var v = @W@.ha.view_mut()\n        v[1] = H(5)', 'stop'),
    'view_part_assigned': ('var v = @W@.ha.view_mut()\n        v[1].c = Conn(5)', 'stop'),
    'view_nocopy_assigned': ('var v = @W@.ca.view_mut()\n        v[1] = Conn(5)', 'stop'),
    'array_set_receiver_index_runs': ('ws[last()].ca.set(1, Conn(5))', 'stop', ('list_element',)),
    'vector_set_receiver_index_runs': ('ws[last()].hb.set(last(), H(5))', 'stop', ('list_element',)),
    'other_array_set_receiver_index_runs': ('ws[last() - 1].ca.set(1, Conn(5))', 'run',
                                            ('list_element',)),
    'plain_field': ('@W@.n = 9', 'run'),
    'vector_push': ('@W@.cb.push(Conn(5))', 'run'),
    'other_value': ('var w2 = W(2)\n        w2.ca.set(1, Conn(5))\n        w2.cb.clear()\n'
                    '        w2.ha[last()].c = Conn(5)\n        w2.ha.reverse()', 'run'),
}
H_PLACES = {
    'list_element': ('var hs: [H] = [H(1), H(1), H(1)]', 'hs[1]', 'hs'),
    'fixed_element': ('var hs: [H; 3] = [H(1), H(1), H(1)]', 'hs[1]', 'hs'),
    'vector_element': ('var hs: [H; <=4] = [H(1), H(1), H(1)]', 'hs[1]', 'hs'),
    'field_list_element': ('var r = Reg()', 'r.hs[1]', 'r.hs'),
    # The list is the field of an element at an index that runs code: it
    # is not a place to read again, so it cannot be pinned by its name.
    # The value is lent where it lies, as before, and the buffer it lies
    # in is pinned by its address: only the cells that release the
    # element apply (the callee sees a change made to the value there).
    'computed_outer_index': ('var rs: [Reg] = [Reg(), Reg()]', 'rs[last()].hs[1]', 'rs[1].hs'),
}
IN_PLACE_CHANGES = ('clear', 'list_replaced', 'list_emptied', 'removed')
H_CHANGES = {
    'set': ('@L@.set(1, H(5))', 'stop', None),
    'assigned': ('@L@[1] = H(5)', 'stop', None),
    'assigned_index_runs': ('@L@[last()] = H(5)', 'stop', None),
    'part_assigned_index_runs': ('@L@[last()].c = Conn(5)', 'stop', None),
    'method_index_runs': ('@L@[last()].c.setv(5)', 'stop', None),
    'clear': ('@L@.clear()', 'stop', ('list_element', 'vector_element', 'field_list_element')),
    'list_replaced': ('@L@ = [H(7), H(8), H(9)]', 'stop', None),
    'list_emptied': ('@L@ = []', 'stop', ('list_element', 'field_list_element')),
    'owner_replaced': ('r = Reg()', 'stop', ('field_list_element',)),
    'pushed_then_changed': ('@L@.push(H(9))\n        @L@[1].c.setv(5)', 'stop',
                            ('list_element', 'vector_element', 'field_list_element')),
    'other_element_set': ('@L@.set(0, H(5))', 'run', None),
    'other_element_assigned': ('@L@[0] = H(5)', 'run', None),
    'other_element_changed': ('@L@[0].c.setv(5)', 'run', None),
    'plain_field': ('@L@[1].n = 9', 'run', None),
    'reversed': ('@L@.reverse()', 'run', None),
    'reversed_then_changed': ('@L@.reverse()\n        @L@[1].c.setv(5)', 'stop', None),
    'other_popped': ('@L@.pop()', 'run', ('list_element', 'vector_element', 'field_list_element')),
    'other_removed': ('@L@.remove(2)', 'run', ('list_element', 'vector_element', 'field_list_element')),
    'other_removed_before': ('@L@.remove(0)', 'run',
                             ('list_element', 'vector_element', 'field_list_element')),
    'inserted_before': ('@L@.insert(0, H(9))', 'run',
                        ('list_element', 'vector_element', 'field_list_element')),
    'moved_then_changed': ('@L@.remove(0)\n        @L@[0].c.setv(5)', 'stop',
                           ('list_element', 'vector_element', 'field_list_element')),
    'moved_then_old_place_changed': ('@L@.remove(0)\n        @L@[1].c.setv(5)', 'run',
                                     ('list_element', 'vector_element', 'field_list_element')),
    'removed': ('@L@.remove(1)', 'stop', ('list_element', 'vector_element', 'field_list_element')),
    'pushed': ('@L@.push(H(9))', 'run', ('list_element', 'vector_element', 'field_list_element')),
}

# The receiver of a method that does not change it is lent like an
# argument, in both spellings of the call (`h.peek(f)` and `HR.peek(h, f)`:
# the second was lent where it lies, found by probing). HR holds an object
# declared `nocopy`, HM a lock.
R_DECLS = '''object HR {
    var c: Conn
    var n: Int
    init(n: Int) { self.c = Conn(n)  self.n = n }
    readonly func peek(f: func() -> Void) -> Int {
        f()
        return self.c.v + self.n
    }
}
object HM {
    var m: Mutex[Int]
    var n: Int
    init(n: Int) { self.m = Mutex[Int](n)  self.n = n }
    readonly func peek(f: func() -> Void) -> Int {
        f()
        return self.n + 1
    }
}
object OR {
    var h: @T@
    var n: Int
    init() { self.h = @T@(1)  self.n = 1 }
}
var G: @T@ = @T@(1)
'''
R_PLACES = {
    'variable': ('var h = @T@(1)', 'h'),
    'global': ('', 'G'),
    'field': ('var o = OR()', 'o.h'),
    'fixed_element': ('var hs: [@T@; 2] = [@T@(1), @T@(1)]', 'hs[1]'),
    'vector_element': ('var hs: [@T@; <=3] = [@T@(1), @T@(1)]', 'hs[1]'),
}
R_SPELLINGS = {
    'method': '@H@.peek(@F@)',
    'static': '@T@.peek(@H@, @F@)',
}
# change: (statement, expectation, the holders it applies to)
R_CHANGES = {
    'plain_field': ('@H@.n = 9', 'run', ('HR', 'HM')),
    'nocopy_method': ('@H@.c.setv(5)', 'stop', ('HR',)),
    'nocopy_replaced': ('@H@.c = Conn(5)', 'stop', ('HR',)),
    'replaced': ('@H@ = @T@(5)', 'stop', ('HR', 'HM')),
}


def cases():
    for holder in ('HR', 'HM'):
        for place, (decl, lent) in R_PLACES.items():
            for spelling, call in R_SPELLINGS.items():
                for change, (text, want, holders) in R_CHANGES.items():
                    if holder not in holders:
                        continue
                    fn = 'func() { ' + text.replace('@H@', lent) + ' }'
                    expr = call.replace('@H@', lent).replace('@F@', fn)
                    src = (DECLS + R_DECLS + f'''func main() {{
    {decl}
    val got = {expr}
    if got == 2 {{ println("ok") }} else {{ println("WRONG {{got}}") }}
}}
''').replace('@T@', holder)
                    yield f'r-{holder}-{place}-{spelling}-{change}', src, want
    for place, (decl, lent, name) in W_PLACES.items():
        for change, spec in W_CHANGES.items():
            text, want = spec[:2]
            if len(spec) > 2 and place not in spec[2]:
                continue
            body = text.replace('@W@', name)
            src = DECLS + (OUTER if place == 'field' else '') + f'''func main() {{
    {decl}
    val before = sum_w({lent})
    val got = use_w({lent}, func() {{
        {body}
    }})
    if got == before {{ println("ok") }} else {{ println("WRONG {{got}} {{before}}") }}
}}
'''
            yield f'w-{place}-{change}', src, want
    for place, (decl, lent, name) in H_PLACES.items():
        for change, (text, want, only) in H_CHANGES.items():
            if place == 'computed_outer_index':
                if change not in IN_PLACE_CHANGES:
                    continue
            elif only and place not in only:
                continue
            body = text.replace('@L@', name)
            src = DECLS + f'''func main() {{
    {decl}
    val got = use_h({lent}, func() {{
        {body}
    }})
    if got == 2 {{ println("ok") }} else {{ println("WRONG {{got}}") }}
}}
'''
            yield f'h-{place}-{change}', src, want


def run_one(ironc, work, name, src, want):
    path = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                           timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'the build timed out'
    if b.returncode != 0:
        return name, 'does not build: ' + (b.stdout + b.stderr)[-600:]
    try:
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=300, errors='replace')
    except subprocess.TimeoutExpired:
        return name, 'the run timed out'
    finally:
        if os.path.exists(exe):
            os.remove(exe)
    err = r.stderr
    if 'Invalid read' in err or 'Invalid write' in err or 'Invalid free' in err:
        return name, 'memory error: ' + err[:600]
    if want == 'stop':
        if r.returncode in (134, -6) and any(s in err for s in STOPS):
            return name, None
        return name, f'not stopped (exit {r.returncode}): {r.stdout.strip()} {err[:300]}'
    if r.returncode != 0:
        return name, f'stopped or failed (exit {r.returncode}): {err[:400]}'
    if r.stdout.strip() != 'ok':
        return name, f'the callee did not read the value as it was: {r.stdout.strip()}'
    return name, None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc, work = sys.argv[1], sys.argv[2]
    jobs, only = 4, None
    args = sys.argv[3:]
    while args:
        a = args.pop(0)
        if a == '-j':
            jobs = int(args.pop(0))
        elif a == '--only':
            only = args.pop(0)
    if not shutil.which('valgrind'):
        print('nocopy_change_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    todo = [c for c in cases() if not only or only in c[0]]
    failed = []
    with ThreadPoolExecutor(jobs) as ex:
        for name, why in ex.map(lambda c: run_one(ironc, work, *c), todo):
            if why:
                failed.append((name, why))
    for name, why in failed:
        print(f'FAIL {name}: {why}')
    if failed:
        print(f'nocopy_change_matrix FAILED ({len(failed)} of {len(todo)} programs)')
        return 1
    stops = sum(1 for c in todo if c[2] == 'stop')
    print(f'nocopy_change_matrix OK ({len(todo)} programs: {stops} stopped, {len(todo) - stops} '
          f'read the value as it was)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
