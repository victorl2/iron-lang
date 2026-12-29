#!/usr/bin/env python3
"""The matrix of #3788: the turns of a parallel `for` write the object that a
global shares, and no write names the global.

    race    every turn writes one object: the handle is the global itself or
            is reached from it by fields alone. E0380 in every mode, a build
            without the checker too.
    own     each turn writes an object of its own (an element, a new object),
            or only reads. Accepted without the checker.
    locked  something could order the turns: left to the checked modes.
    known   a race that a build without the checker still accepts, because
            which object it is depends on more than the way to it.

Every program is checked by a build without the checker, and the races with
`on` and `strict` as well.

Usage: turn_shared_object_matrix.py IRONC [--jobs N] [--run]

`--run` builds every program with the thread sanitizer and says what it saw,
with a compiler that accepts the races: not a part of the test.
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''object Page {
    var n: Int
    var text: StringBuilder
    var rows: [Int]
    var next: shared Page?
    init() {
        self.n = 0
        self.text = StringBuilder.new()
        self.rows = []
        self.next = null
    }
    func add() { self.n += 1 }
    func put(i: Int) { self.rows[i % 4] = i }
    func add_named() {
        val me = self.next
        if me != null { me.n += 1 }
    }
}

object Hold {
    var page: shared Page
    var other: shared Page
    init(page: shared Page, other: shared Page) {
        self.page = page
        self.other = other
    }
    func fill() {
        val h = self.page
        h.n += 1
    }
    func renew() { self.page = shared Page() }
    func refill() {
        self.page = shared Page()
        self.page.n += 1
        poke(self.page)
    }
    func set(h: shared Page) { self.page = h }
    func set_new(h: shared Page) {
        self.page = h
        self.renew()
    }
    readonly func get() -> shared Page { return self.page }
}

object Shelf {
    val pages: [shared Page]
    init() { self.pages = [shared Page(), shared Page(), shared Page(), shared Page()] }
    readonly func fill_own(i: Int) {
        val h = self.pages[i % 4]
        h.n += 1
    }
    readonly func at(i: Int) -> shared Page { return self.pages[i % 4] }
}

object Top {
    var hold: Hold
    init() { self.hold = Hold(shared Page(), shared Page()) }
}

object Board {
    var n: Int
    var xs: [Int]
    init() {
        self.n = 0
        self.xs = [0, 0, 0, 0]
    }
}

-- keeps the global in a field of its own
object Worker {
    val page: shared Page
    init() { self.page = page }
    readonly func run() {
        val h = self.page
        h.n += 1
    }
}

-- takes an element of a list
object Picker {
    var page: shared Page
    init(i: Int) { self.page = pages[i % 4] }
}

-- its end writes the global's object
object Tick {
    val k: Int
    init(k: Int) { self.k = k }
    drop {
        val h = page
        h.n += 1
    }
}

enum Slot {
    Empty,
    Full(shared Page)
}

val page = shared Page()
var vpage: shared Page = shared Page()
val linked = shared Page()
val hold = Hold(shared Page(), shared Page())
val shold = shared Hold(shared Page(), shared Page())
val shelf = Shelf()
val sshelf = shared Shelf()
val top = shared Top()
val far = page.weak()
var vhold = Hold(shared Page(), shared Page())
var board = Board()
val worker = Worker()
var maybe: shared Page? = shared Page()
val slot = Slot.Full(shared Page())
val pair = (shared Page(), 1)
val pages: [shared Page] = [shared Page(), shared Page(), shared Page(), shared Page()]
val table: Map[Int, shared Page] = filled()
val holds: [Hold] = [Hold(shared Page(), shared Page()), Hold(shared Page(), shared Page()),
                     Hold(shared Page(), shared Page()), Hold(shared Page(), shared Page())]

func poke(h: shared Page) { h.n += 1 }
func poke_text(h: shared Page) { h.text.push_str("x") }
func poke_far(h: shared Page) { poke(h) }
func poke_local(h: shared Page) {
    val x = h
    x.n += 1
}
func poke_var(var n: Int) { n += 1 }
func put(h: shared Page, i: Int) { h.rows[i % 4] = i }
func poke_other(h: Hold) { poke(h.other) }
func store(v: ViewMut[Int], i: Int) { v[i % 4] = i }
func whole() -> Hold { return hold }
func linked_new(h: shared Page) -> shared Page {
    val n = shared Page()
    n.next = h
    return n
}
func poke_hold(h: Hold) { poke(h.page) }
func poke_shold(h: shared Hold) { h.page.n += 1 }
func poke_hold_local(h: Hold) {
    val x = h.page
    x.n += 1
}
func poke_shelf(h: Shelf, i: Int) { poke(h.pages[i % 4]) }
func poke_shelf_local(h: Shelf, i: Int) {
    val x = h.pages[i % 4]
    poke(x)
}
func walk(h: shared Page, k: Int) {
    if k > 0 { walk(h, k - 1) } else { h.n += 1 }
}
func nth(h: shared Page, k: Int) -> shared Page {
    val x = h.next
    if k > 0 and x != null { return nth(x, k - 1) }
    return h
}
func poke_nth(h: shared Page, k: Int) {
    val x = h.next
    if k > 0 and x != null { poke_nth(x, k - 1) } else { h.n += 1 }
}
func poke_renewed(var h: Hold) {
    h.renew()
    poke(h.page)
}
func filled() -> Map[Int, shared Page] {
    var m: Map[Int, shared Page] = Map()
    for k in range(4) { m.put(k, shared Page()) }
    return m
}
func chain(k: Int) -> shared Page {
    val h = shared Page()
    if k > 1 { h.next = chain(k - 1) }
    return h
}
func peek(h: shared Page) -> Int { return h.n }
func get() -> shared Page { return page }
func get_far() -> shared Page { return get() }
func get_field() -> shared Page { return hold.page }
func get_own(i: Int) -> shared Page { return pages[i % 4] }
func same(h: shared Page) -> shared Page { return h }
func first(h: Hold) -> shared Page { return h.page }
func pick(h: Shelf, i: Int) -> shared Page { return h.pages[i % 4] }
func pick_of(xs: [shared Page], i: Int) -> shared Page { return xs[i % 4] }
func both(h: shared Page) -> (shared Page, shared Page) { return (h, shared Page()) }
func keep[T](x: T) -> T { return x }
'''

# name -> the statements of the function `add(i)` that every turn calls.
RACES = {
    # ways to the object
    'local': 'val h = page; h.n += 1',
    'local_of_var_global': 'val h = vpage; h.n += 1',
    'local_of_local': 'val h = page; val k = h; k.n += 1',
    'local_var': 'var h = page; h.n += 1',
    'local_assigned': 'var h = shared Page(); h = page; h.n += 1',
    'local_on_one_path': 'var h = shared Page(); if i % 2 == 0 { h = page }; h.n += 1',
    'helper': 'poke(page)',
    'helper_far': 'poke_far(page)',
    'helper_local': 'poke_local(page)',
    'helper_of_local': 'val h = page; poke(h)',
    'method': 'val h = page; h.add()',
    'method_behind': 'linked.add_named()',
    'field': 'val h = hold.page; h.n += 1',
    'field_of_local': 'val b = hold; b.page.n += 1',
    'field_of_shared': 'val h = shold.page; h.n += 1',
    'field_of_shared_local': 'val b = shold; b.page.n += 1',
    'field_deep': 'val h = top.hold.page; h.n += 1',
    'field_deep_local': 'val t = top; val b = t.hold; val h = b.page; h.n += 1',
    'field_method': 'vhold.fill()',
    'field_method_shared': 'shold.fill()',
    'field_method_deep': 'top.hold.fill()',
    'field_helper': 'poke(hold.page)',
    'object_helper': 'poke_hold(hold)',
    'object_helper_shared': 'poke_shold(shold)',
    'object_helper_local': 'poke_hold_local(hold)',
    'object_helper_deep': 'poke_hold(top.hold)',
    'returned': 'val h = get(); h.n += 1',
    'returned_direct': 'get().n += 1',
    'returned_far': 'get_far().n += 1',
    'returned_field': 'get_field().n += 1',
    'returned_method': 'hold.get().n += 1',
    'returned_method_local': 'val h = shold.get(); h.n += 1',
    'returned_given': 'same(page).n += 1',
    'returned_out_of': 'first(hold).n += 1',
    'returned_to_helper': 'poke(get())',
    'returned_object': 'val b = whole(); b.page.n += 1',
    'returned_generic': 'keep(page).n += 1',
    'weak_global': 'val h = far.shared(); if h != null { h.n += 1 }',
    'weak_local': 'val w = page.weak(); val h = w.shared(); if h != null { h.n += 1 }',
    'weak_helper': 'val h = page.weak().shared(); if h != null { poke(h) }',
    'optional': 'val h = maybe; if h != null { h.n += 1 }',
    'optional_helper': 'val h = maybe; if h != null { poke(h) }',
    'optional_field': 'val h = linked.next; if h != null { h.n += 1 }',
    'enum_payload': 'match slot { Slot.Full(h) -> { h.n += 1 } Slot.Empty -> {} }',
    'tuple_part': 'val (h, k) = pair; h.n += 1',
    'wrapper_made': 'val w = Hold(page, shared Page()); w.page.n += 1',
    'wrapper_stored': 'var w = Hold(shared Page(), shared Page()); w.page = page; w.page.n += 1',
    'inner_lambda_given': 'val f = func(h: shared Page) { h.n += 1 }; f(page)',
    'inner_lambda_capture': 'val h = page; val f = func() { h.n += 1 }; f()',
    'worker_global': 'worker.run()',
    'worker_local': 'val w = Worker(); w.run()',
    'worker_field': 'val w = Worker(); w.page.n += 1',
    'wrapper_method': 'var w = Hold(page, shared Page()); w.fill()',
    'wrapper_set': 'var w = Hold(shared Page(), shared Page()); w.set(page); w.page.n += 1',
    'wrapper_helper': 'val w = Hold(page, shared Page()); poke_hold(w)',
    'wrapper_changed_beside': 'var w = Hold(page, shared Page()); w.other = shared Page(); w.page.n += 1',
    'recursion': 'walk(page, i % 3)',
    'drop_block': 'val t = Tick(i); val k = t.k',
    'deferred': 'val h = page; defer h.add()',
    'handle_copied': 'val h = page.copy(); h.n += 1',
    'handle_in_alias': 'val w = shared Hold(page, shared Page()); val z = w; z.page.n += 1',
    'wrapper_in_loop': 'for k in range(3) { val w = Hold(page, shared Page()); w.page.n += 1 }',
    # kinds of write
    'var_parameter': 'val h = page; poke_var(h.n)',
    'rows_sorted': 'val h = page; h.rows.sort()',
    'text': 'val h = page; h.text.push_str("x")',
    'text_helper': 'poke_text(page)',
    'rows': 'val h = page; h.rows.push(1)',
    'assigned': 'val h = page; h.n = i',
    'handle_replaced': 'val h = page; h.next = null',
}
OWN = {
    'element': 'val h = pages[i % 4]; h.n += 1',
    'element_helper': 'poke(pages[i % 4])',
    'element_get': 'val h = pages.get(i % 4); if h != null { h.n += 1 }',
    'element_field': 'val h = shelf.pages[i % 4]; h.n += 1',
    'element_field_local': 'val b = sshelf; val h = b.pages[i % 4]; h.n += 1',
    'element_field_helper': 'poke_shelf(shelf, i)',
    'element_field_helper_far': 'poke_shelf_local(shelf, i)',
    'element_method': 'sshelf.fill_own(i)',
    'element_object': 'val b = holds[i % 4]; b.page.n += 1',
    'element_object_helper': 'poke_hold(holds[i % 4])',
    'element_object_local': 'val b = holds[i % 4]; val h = b.page; h.n += 1',
    'element_returned': 'get_own(i).n += 1',
    'element_returned_method': 'shelf.at(i).n += 1',
    'element_picked': 'pick(shelf, i).n += 1',
    'element_picked_list': 'val h = pick_of(pages, i); h.n += 1',
    'element_of_local_list': 'val b = sshelf; val xs = b.pages.copy(); val h = xs[i % 4]; h.n += 1',
    'element_generic': 'keep(pages[i % 4]).n += 1',
    'element_weak': 'val h = pages[i % 4].weak().shared(); if h != null { h.n += 1 }',
    'element_searched': 'for k in range(4) { if k == i % 4 { val h = pages[k]; h.n += 1 } }',
    'element_looped': 'var k = 0; for h in pages { if k == i % 4 { h.n += 1 }; k += 1 }',
    'part_element': 'val h = page; h.rows[i % 4] = i',
    'part_element_set': 'val h = page; h.rows.set(i % 4, i)',
    'part_element_method': 'val h = page; h.put(i)',
    'part_element_helper': 'put(page, i)',
    'wrapper_other_helper': 'val w = Hold(page, shared Page()); poke_other(w)',
    'returned_new_linked': 'linked_new(page).n += 1',
    'new_object': 'val h = shared Page(); h.n += 1',
    'new_object_linked': 'val h = shared Page(); h.next = page; h.n += 1',
    'replaced': 'var h = page; h = shared Page(); h.n += 1',
    'replaced_helper': 'var h = page; val k = h.n; h = shared Page(); poke(h)',
    'wrapper_other_field': 'val w = Hold(page, shared Page()); w.other.n += 1',
    'wrapper_field_replaced': 'var w = Hold(page, shared Page()); w.page = shared Page(); w.page.n += 1',
    'copy_field_replaced': 'var b = hold; b.page = shared Page(); b.page.n += 1',
    'copy_renewed': 'var b = hold; b.renew(); b.page.n += 1',
    'other_part': 'val (a, b) = both(page); b.n += a.n',
    'other_part_literal': 'val (a, b) = (page, shared Page()); b.n += a.n',
    'copy_refilled': 'var w = Hold(page, shared Page()); w.refill()',
    'copy_renewed_by_helper': 'var w = Hold(page, shared Page()); poke_renewed(w)',
    'wrapper_set_new': 'var w = Hold(page, shared Page()); w.set(shared Page()); w.page.n += 1',
    'wrapper_set_then_new': 'var w = Hold(page, shared Page()); w.set_new(page); w.page.n += 1',
    'wrapper_set_element': 'var w = Hold(page, shared Page()); w.set(pages[i % 4]); w.page.n += 1',
    'wrapper_of_element': 'var w = Hold(pages[i % 4], page); w.fill(); poke_hold(w); w.page.n += 1',
    'picker': 'val w = Picker(i); w.page.n += 1',
    'recursion_element': 'walk(pages[i % 4], i % 3)',
    'alias_field_replaced': 'val w = shared Hold(page, shared Page()); val z = w; z.page = shared Page(); w.page.n += 1',
    'alias_renewed': 'val w = shared Hold(page, shared Page()); val z = w; z.renew(); w.page.n += 1',
    'element_of_map': 'val h = table.get(i % 4); if h != null { h.n += 1 }',
    'element_next': 'val h = pages[i % 4]; val k = h.next; if k != null { k.n += 1 }',
    'linked_element': 'val h = shared Page(); h.next = pages[i % 4]; val k = h.next; if k != null { k.n += 1 }',
    'chain_walked': 'var h = linked; for k in range(i % 4) { val x = h.next; if x != null { h = x } }; h.n += 1',
    'chain_recursion': 'nth(linked, i % 4).n += 1',
    'chain_recursion_local': 'val h = nth(linked, i % 4); poke(h)',
    'chain_recursion_write': 'poke_nth(linked, i % 4)',
    'loop_replaced': 'var h = page; for k in range(3) { h = shared Page(); h.n += 1 }',
    'read': 'val h = page; val k = h.n',
    'read_helper': 'val k = peek(page)',
    'read_returned': 'val k = get().n + hold.get().n',
}
LOCKS = '''
val GATE = Mutex(0)
var TOTAL = 0
object Desk {
    val gate: Mutex[Int]
    var n: Int
    init() {
        self.gate = Mutex(0)
        self.n = 0
    }
}
val desk = shared Desk()
val desks: [shared Desk] = [shared Desk()]
val kept = Mutex(shared Page())
val stop = AtomicBool.new(false)
func raise_desk(d: shared Desk) {
    val g = d.gate.lock()
    d.n += 1
}
func the_desk() -> shared Desk { return desk }
func enter(m: Mutex[Int]) {
    val g = m.lock()
    poke(page)
}
'''
LOCKED = {
    'global_lock': 'val g = GATE.lock(); val h = page; h.n += 1',
    'global_lock_helper': 'val g = GATE.lock(); poke(page)',
    'global_lock_field': 'val g = GATE.lock(); val h = hold.page; h.n += 1',
    'global_lock_returned': 'val g = GATE.lock(); get().n += 1',
    'list_lock': 'val g = desks[0].gate.lock(); poke(page)',
    'global_lock_weak': 'val g = GATE.lock(); val h = far.shared(); if h != null { h.n += 1 }',
    'global_lock_method': 'val g = GATE.lock(); vhold.fill()',
    'own_lock': 'val d = desk; val g = d.gate.lock(); d.n += 1',
    'own_lock_helper': 'raise_desk(desk)',
    'lock_of_another': 'val d = desk; val g = d.gate.lock(); poke(page)',
    'lock_of_another_returned': 'val g = the_desk().gate.lock(); val h = page; h.n += 1',
    'lock_given': 'enter(GATE)',
    'kept_in_lock': 'val g = kept.lock(); val h = g.get(); h.n += 1',
    'atomic': 'while not stop.compare_and_set(false, true) {}; val h = page; h.n += 1; stop.set(false)',
}
KNOWN = {
    # an index stands on the way: all turns take the same element
    'fixed_element': 'val h = pages[0]; h.n += 1',
    'list_of_one': 'val xs = [page]; val h = xs[0]; h.n += 1',
    'every_element': 'for h in pages { h.n += 1 }',
    # the function names a global that holds a lock, which it does not take
    'beside_a_lock_holder': 'val d = desk; d.n += 1; TOTAL += 1',
    # how far it is differs, or not
    'last_of_chain': 'var h = linked; while h.next != null { val k = h.next; if k != null { h = k } }; h.n += 1',
    # a part of a new value that a call made
    'tuple_from_call': 'val (a, b) = both(page); a.n += 1',
}
# A lambda written outside the loop, which the turns call. What it does with an
# object it did not make is E0379 already.
LAMBDA = ['local', 'helper', 'field', 'returned', 'weak_global', 'text', 'wrapper_made']


def program(stmts, locks, bound):
    lines = '\n'.join('        ' + s for s in stmts.split('; '))
    setup = '    linked.next = chain(3)\n    page.rows = [0, 0, 0, 0]\n'
    if bound:
        return (HEAD + '\nfunc main() {\n' + setup + '    val add = func(i: Int) {\n' + lines +
                '\n    }\n    for i in range(4) parallel { add(i) }\n}\n')
    return ('import atomic\n' * locks + HEAD + (LOCKS if locks else '') + '\nfunc add(i: Int) {\n' + lines +
            '\n}\n\nfunc main() {\n' + setup + '    for i in range(4) parallel { add(i) }\n}\n')


def cells():
    for kind, table in (('race', RACES), ('own', OWN), ('locked', LOCKED), ('known', KNOWN)):
        for name, stmts in table.items():
            yield kind, name, program(stmts, kind == 'locked' or 'desk' in stmts, False)
    for kind, table, names in (('race', RACES, LAMBDA),):
        for name in names:
            yield kind, 'lambda_' + name, program(table[name], False, True)


def run(args, **more):
    p = subprocess.run(args, capture_output=True, text=True, errors='replace', timeout=600, **more)
    return p.returncode, p.stdout + p.stderr


def check(tool, path, mode):
    code, out = run([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, path])
    return code, [x for x in out.split('\n') if x.startswith('error')], out


def one(tool, work, cell, sanitize):
    kind, name, text = cell
    path = os.path.join(work, f'{kind}_{name}.iron')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text)
    if sanitize:
        exe = path[:-5]
        with open(path, 'w', encoding='utf-8') as f:
            f.write(text.replace('parallel { add(i) }', 'parallel { for r in range(20000) { add(i) } }'))
        code, out = run([tool, 'build', '--borrow-check=off', path, '-o', exe],
                        env=dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O1'))
        if code:
            return [f'{kind} {name}: not built: {out.splitlines()[0]}']
        # (#2470: the cleanup entry of an init that panics is one for all threads)
        quiet = exe + '.quiet'
        with open(quiet, 'w', encoding='utf-8') as f:
            f.write('race:iron_init_cleanup\n')
        env = dict(os.environ, TSAN_OPTIONS=f'exitcode=0 suppressions={quiet}')
        seen = any('ThreadSanitizer: data race' in run([exe], env=env)[1] for _ in range(8))
        return [f'{kind} {name}: ' + ('a race' if seen else 'no report')]
    bad = []
    for mode in ('off', 'on', 'strict') if kind == 'race' else ('off',):
        code, errors, out = check(tool, path, mode)
        codes = r'error\[E03(79|80)\]' if name.startswith('lambda_') else r'error\[E0380\]'
        if kind == 'race':
            if code == 0 or not any('[E0380]' in e for e in errors) or not all(re.match(codes, e) for e in errors):
                bad.append(f'{kind} {name} ({mode}): not refused with E0380: {errors or code}')
        elif code or errors:
            bad.append(f'{kind} {name} ({mode}): refused: {errors or out[-300:]}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--run', action='store_true')
    a = ap.parse_args()
    todo = list(cells())
    with tempfile.TemporaryDirectory() as work, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        said = [x for r in pool.map(lambda c: one(os.path.abspath(a.ironc), work, c, a.run), todo) for x in r]
    print('\n'.join(said))
    if a.run:
        return 0
    if said:
        print(f'turn_shared_object_matrix: {len(said)} wrong answers')
        return 1
    print(f'turn_shared_object_matrix OK: {len(todo)} programs')
    return 0


if __name__ == '__main__':
    sys.exit(main())
