#!/usr/bin/env python3
"""Which element of a list does each turn of a parallel `for` write (#3794)?

Writes random functions `f(i)` that every turn calls. Each has a global list
of four handles of its own and writes elements of it: the turn's own, one
that a loop finds by comparing with the turn, or every one; directly, by a
function, by one that compares, through an object made around the handle.

The truth is the program itself: a build that calls the functions one turn
after the other prints which element each turn writes, and two turns that
write one element race. The answer is a check of the same functions under a
parallel `for`, with no `--borrow-check`.

A function whose turns write no element twice must not be refused: that is a
failure. One that is accepted though two turns write one element is counted
only: such a build refuses what surely is one element for all turns, or for
two that it can follow to the write (#3818), and leaves the rest to the
checked modes.

Conditions compare what a loop counts with the turn. A condition on the turn
alone (`if i == 0 { .. }`) is not written: what one path writes counts as
written, as for a global written by its name (manual 6.9.8).

With `--given` the functions also name an element through what they give to
others (#3806): `at(pages, k)`, a part of a tuple or a field of an object
that a call made, a function that writes the element of a global it is told,
a number that a call changed or gave.

Usage: turn_element_fuzz.py IRONC WORKDIR FIRST COUNT [-jN] [--given]
"""
import concurrent.futures
import os
import random
import re
import subprocess
import sys

FUNCTIONS = 60
HEAD = '''object Page {
    val id: Int
    var n: Int
    init(id: Int) {
        self.id = id
        self.n = 0
    }
}
object Pick {
    val k: Int
    val at: shared Page
    init(k: Int, at: shared Page) {
        self.k = k
        self.at = at
    }
}
GLOBALS
func hit(h: shared Page) {
    h.n += 1
    SAY
}
func hit_if(h: shared Page, a: Int, b: Int) { if a == b { hit(h) } }
func hit_pick(p: Pick) { hit(p.at) }
func hit_pick_if(p: Pick, b: Int) { if p.k == b { hit(p.at) } }
func give(h: shared Page, a: Int, b: Int) -> shared Page {
    if a != b { return shared Page(9) }
    return h
}
func same(h: shared Page) -> shared Page { return h }
'''
GIVEN = '''object Shelf {
    val pages: [shared Page]
    var k: Int
    init(pages: [shared Page], k: Int) {
        self.pages = pages.copy()
        self.k = k
    }
    func set(k: Int) { self.k = k }
    readonly func at(k: Int) -> shared Page { return self.pages[k % 4] }
    readonly func own() -> shared Page { return self.pages[self.k % 4] }
    func fill(k: Int) { hit(self.pages[k % 4]) }
    func find(k: Int) {
        var j = 0
        for h in self.pages {
            if j == k { hit(h) }
            j += 1
        }
    }
}
func num(a: Int) -> Int { return a }
func num_of(a: Int, b: Int) -> Int {
    if a == b { return a }
    return b
}
func give_num(var a: Int, b: Int) { a = b }
func at(xs: [shared Page], k: Int) -> shared Page { return xs[k % 4] }
func at_far(xs: [shared Page], k: Int) -> shared Page { return at(xs, k + 1) }
func at_safe(xs: [shared Page], k: Int) -> shared Page {
    if k >= 0 and k < xs.len() { return xs[k] }
    return xs[0]
}
func find(xs: [shared Page], k: Int) -> shared Page {
    for h in xs {
        if h.id == k { return h }
    }
    return shared Page(9)
}
func hit_at(xs: [shared Page], k: Int) { hit(xs[k % 4]) }
func hit_at_if(xs: [shared Page], k: Int, a: Int, b: Int) { if a == b { hit(xs[k % 4]) } }
func hit_find(xs: [shared Page], k: Int) {
    var j = 0
    while j < xs.len() {
        if j == k { hit(xs[j]) }
        j += 1
    }
}
func hit_from(xs: [shared Page], k: Int, n: Int) { for j in range(n) { hit(xs[(k + j) % 4]) } }
func hit_all(xs: [shared Page]) { for h in xs { if h.n < 100000 { hit(h) } } }
func pair(h: shared Page) -> (shared Page, shared Page) { return (h, shared Page(9)) }
func swap(a: shared Page, b: shared Page) -> (shared Page, shared Page) { return (b, a) }
func swap_far(a: shared Page, b: shared Page) -> (shared Page, shared Page) {
    val (c, d) = swap(a, b)
    return (d, c)
}
func two_of(xs: [shared Page], k: Int) -> (shared Page, shared Page) { return (xs[k % 4], xs[(k + 1) % 4]) }
func list_of(h: shared Page) -> [shared Page] { return [shared Page(9), h] }
func pick(k: Int, h: shared Page) -> Pick { return Pick(k, h) }
func shared_pick(k: Int, h: shared Page) -> shared Pick { return shared Pick(k, h) }
'''
# of each function's own list
GIVEN_OWN = '''func at_K(k: Int) -> shared Page { return pagesK[k % 4] }
func at_if_K(k: Int, a: Int, b: Int) -> shared Page {
    if a != b { return shared Page(9) }
    return pagesK[k % 4]
}
func hit_K(k: Int) { hit(pagesK[k % 4]) }
func hit_if_K(k: Int, a: Int, b: Int) { if a == b { hit(pagesK[k % 4]) } }
func pair_K(k: Int) -> (shared Page, shared Page) { return (shared Page(9), pagesK[k % 4]) }
'''


class Writer:
    """One function. `ints` are the names of numbers in view, `handles`
    those of handles, with whether each is a `var`."""

    def __init__(self, r, k):
        self.r, self.k, self.out, self.names = r, k, [], 0

    def name(self, letter):
        self.names += 1
        return letter + str(self.names)

    def turn(self):
        return self.r.choice(['i', 'i', '(i + 1) % 4', '(i * 3) % 4'])

    def counted(self, ints, handles):
        """What differs between the turns of a loop around, or None."""
        names = [a for a in ints if a[0] == 'q'] + [a + '.id' for a, _ in handles if a[0] == 'p']
        return self.r.choice(names) if names else None

    def pair(self, ints, handles):
        v = self.counted(ints, handles)
        return (v, self.turn()) if v else ('1', '1')

    def condition(self, ints, handles):
        v = self.counted(ints, handles)
        if not v:
            return None
        return self.r.choice([f'{v} == {self.turn()}', f'{v} == {self.turn()}', f'{self.turn()} == {v} and {v} < 9',
                              f'{v} == {self.turn()} and {self.r.choice(ints)} < 9'])

    def handle(self, ints, handles):
        x = self.r.random()
        if handles and x < 0.5:
            return self.r.choice(handles)[0]
        if x < 0.85:
            return f'pages{self.k}[({self.r.choice(ints)}) % 4]'
        if x < 0.93:
            return f'same({self.handle(ints, handles)})'
        a, b = self.pair(ints, handles)
        return f'give({self.handle(ints, handles)}, {a}, {b})'

    def write(self, ints, handles):
        h, (a, b) = self.handle(ints, handles), self.pair(ints, handles)
        return self.r.choice([f'hit({h})', f'hit({h})', f'hit_if({h}, {a}, {b})',
                              f'hit_pick(Pick({self.r.choice(ints)}, {h}))', f'hit_pick_if(Pick({a}, {h}), {b})'])

    def body(self, depth, ints, handles, looped):
        r, ints, handles, pad = self.r, list(ints), list(handles), '    ' * (depth + 1)
        for _ in range(r.randrange(1, 4)):
            x = r.random()
            condition = self.condition(ints, handles)
            changed = [a for a, var in handles if var]
            counts = [a for a in ints if a[0] == 'k']
            if x < 0.12:
                var = r.random() < 0.5
                name = self.name('h')
                self.out.append(f'{pad}{"var" if var else "val"} {name} = {self.handle(ints, handles)}')
                handles.append((name, var))
            elif x < 0.2:
                name = self.name('k')
                self.out.append(f'{pad}var {name} = {r.choice(ints)}')
                ints.append(name)
            elif x < 0.3 and changed:
                self.out.append(f'{pad}{r.choice(changed)} = {self.handle(ints, handles)}')
            elif x < 0.38 and counts:
                self.out.append(f'{pad}{r.choice(counts)} = {r.choice(ints)}')
            elif x < 0.5 and depth < 4 and condition:
                self.out.append(f'{pad}if {condition} {{')
                self.body(depth + 1, ints, handles, looped)
                if r.random() < 0.3:
                    self.out.append(pad + '} else {')
                    self.body(depth + 1, ints, handles, looped)
                self.out.append(pad + '}')
            elif x < 0.7 and depth < 3:
                if r.random() < 0.5:
                    name = self.name('p')
                    self.out.append(f'{pad}for {name} in pages{self.k} {{')
                    self.body(depth + 1, ints, handles + [(name, False)], True)
                else:
                    name = self.name('q')
                    self.out.append(f'{pad}for {name} in range(4) {{')
                    self.body(depth + 1, ints + [name], handles, True)
                self.out.append(pad + '}')
            elif x < 0.76 and looped and condition:
                self.out.append(f'{pad}if {condition} {{ {r.choice(["break", "continue"])} }}')
            else:
                self.out.append(pad + self.write(ints, handles))

    def text(self):
        self.body(0, ['i'], [], False)
        return f'func f{self.k}(i: Int) {{\n' + '\n'.join(self.out) + '\n}\n'


class GivenWriter(Writer):
    """As Writer, with functions between the turn and the element. `s1` is a
    Shelf of the list, `s2` one whose number changes. A function has either
    conditions or elements that every turn names alike (`at(pages, 2)`): under
    two conditions that exclude each other such an element is never written,
    and counts as written all the same."""

    def __init__(self, r, k):
        super().__init__(r, k)
        self.alike = r.random() < 0.4

    def pair(self, ints, handles):
        return ('1', '1') if self.alike else super().pair(ints, handles)

    def condition(self, ints, handles):
        return None if self.alike else super().condition(ints, handles)

    def number(self, ints):
        a, x = self.r.choice(ints), self.r.random()
        return a if x < 0.5 else self.r.choice(['0', '1', '2', '3'] if self.alike else ints) if x < 0.75 else \
            f'num({a})' if x < 0.9 else f'num_of({a}, {self.r.choice(ints)})'

    def handle(self, ints, handles):
        x, k, n = self.r.random(), self.k, self.number(ints)
        if x < 0.45:
            return super().handle(ints, handles)
        a, b = self.pair(ints, handles)
        return self.r.choice([
            f'at(pages{k}, {n})', f'at_far(pages{k}, {n})', f'at_safe(pages{k}, {n})', f'find(pages{k}, {n})',
            f's1.at({n})', f'Shelf(pages{k}, {n}).own()', 's2.own()', f'at_{k}({n})', f'at_if_{k}({n}, {a}, {b})',
            f'pick({n}, INNER).at', f'shared_pick({n}, INNER).at']).replace(
                'INNER', super().handle(ints, handles) if self.r.random() < 0.7 else f'at(pages{k}, {n})')

    def write(self, ints, handles):
        x, k, n = self.r.random(), self.k, self.number(ints)
        if x < 0.45:
            return super().write(ints, handles)
        a, b = self.pair(ints, handles)
        return self.r.choice([
            f'hit_at(pages{k}, {n})', f'hit_at_if(pages{k}, {n}, {a}, {b})', f'hit_find(pages{k}, {n})',
            f'hit_from(pages{k}, {n}, {self.r.choice(["1", "1", "2"])})', f'hit_{k}({n})',
            f'hit_if_{k}({n}, {a}, {b})', f's1.fill({n})', f's1.find({n})', f'Shelf(pages{k}, {n}).find({n})',
            f'hit(list_of({super().handle(ints, handles)})[{self.r.choice("01")}])'] +
            [f'hit_all(pages{k})'] * (self.alike and self.r.random() < 0.2))

    def body(self, depth, ints, handles, looped):
        r, pad = self.r, '    ' * (depth + 1)
        ints, handles = list(ints), list(handles)
        if depth == 0:
            self.out.append(f'{pad}var s1 = Shelf(pages{self.k}, 0)')
            self.out.append(f'{pad}var s2 = Shelf(pages{self.k}, {self.number(ints)})')
        for _ in range(r.randrange(0, 3)):
            x, counts = r.random(), [a for a in ints if a[0] == 'k']
            if x < 0.5:
                a, b = self.name('h'), self.name('h')
                made = r.choice([f'pair({self.handle(ints, handles)})', f'pair_{self.k}({self.number(ints)})',
                                 f'swap({self.handle(ints, handles)}, shared Page(9))',
                                 f'swap_far({self.handle(ints, handles)}, {self.handle(ints, handles)})',
                                 f'two_of(pages{self.k}, {self.number(ints)})'])
                self.out.append(f'{pad}val ({a}, {b}) = {made}')
                handles += [(a, False), (b, False)]
            elif x < 0.7:
                name = self.name('k')
                self.out.append(f'{pad}var {name} = {self.number(ints)}')
                ints.append(name)
            elif x < 0.85 and counts:
                self.out.append(f'{pad}give_num({r.choice(counts)}, {self.number(ints)})')
            else:
                self.out.append(f'{pad}s2.set({self.number(ints)})')
        super().body(depth, ints, handles, looped)


def run(args):
    p = subprocess.run(args, capture_output=True, text=True, errors='replace', timeout=300)
    return p.returncode, p.stdout + p.stderr


def one(ironc, work, seed, given):
    r = random.Random(seed * 7919 + (3806 if given else 3794))
    functions = [(GivenWriter if given else Writer)(r, k).text() for k in range(FUNCTIONS)]
    head = HEAD + GIVEN + ''.join(re.sub(r'(?<=_)K\b|(?<=pages)K\b', str(k), GIVEN_OWN) for k in range(FUNCTIONS)) \
        if given else HEAD
    head = head.replace('GLOBALS', '\n'.join(
        f'val pages{k}: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3)]'
        for k in range(FUNCTIONS)))
    beside, after = os.path.join(work, f'beside{seed}.iron'), os.path.join(work, f'after{seed}.iron')
    with open(beside, 'w', encoding='utf-8') as f:
        f.write(head.replace('    SAY\n', '') + ''.join(functions) + 'func main() {\n' +
                ''.join(f'    for i in range(4) parallel {{ f{k}(i) }}\n' for k in range(FUNCTIONS)) + '}\n')
    with open(after, 'w', encoding='utf-8') as f:
        f.write(head.replace('SAY', 'println("w {h.id}")') + ''.join(functions) + 'func main() {\n' +
                ''.join(f'    for i in range(4) {{\n        println("t {k} {{i}}")\n        f{k}(i)\n    }}\n'
                        for k in range(FUNCTIONS)) + '}\n')
    code, out = run([ironc, 'check', '--no-borrow-cache', '--borrow-check=off', beside])
    errors = [x for x in out.split('\n') if x.startswith('error')]
    refused = {int(k) for k in re.findall(r'calls `f(\d+)`, which writes', out)}
    if len(errors) != len(refused) or (code != 0) != bool(refused):
        return [f'seed {seed}: the check says something else: {(errors or [out])[0][:300]}'], (0, 0, 0)
    exe = after[:-5]
    code, out = run([ironc, 'build', '--borrow-check=off', after, '-o', exe])
    if code:
        return [f'seed {seed}: not built: {out[max(out.find("error"), 0):][:300]}'], (0, 0, 0)
    code, out = run([exe])
    if code:
        return [f'seed {seed}: the program failed: {out[-300:]}'], (0, 0, 0)
    writers, at = {}, None
    for line in out.split('\n'):
        word = line.split()
        if word and word[0] == 't':
            at = (int(word[1]), int(word[2]))
        elif word and word[1] != '9':      # 9: a new object
            writers.setdefault((at[0], int(word[1])), set()).add(at[1])
    race = {k for (k, _), turns in writers.items() if len(turns) > 1}
    bad = [f'seed {seed}: refused, and no two turns write one element:\n{functions[k]}' for k in sorted(refused - race)]
    return bad, (len(refused & race), len(race - refused), FUNCTIONS - len(refused | race))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('-j')]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith('-j')), 4)
    given = '--given' in args
    args = [a for a in args if a != '--given']
    ironc, work, first, count = os.path.abspath(args[0]), args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        done = list(pool.map(lambda s: one(ironc, work, s, given), range(first, first + count)))
    bad = [x for b, _ in done for x in b]
    refused, left, own = (sum(n[k] for _, n in done) for k in range(3))
    print('\n'.join(bad[:20]))
    print(f'one element for two turns: {refused} refused, {left} left to the checked modes; '
          f'{own} with elements of their own accepted')
    if bad or not refused or not own:
        print(f'turn_element_fuzz: {len(bad)} wrong')
        return 1
    print('turn_element_fuzz OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
