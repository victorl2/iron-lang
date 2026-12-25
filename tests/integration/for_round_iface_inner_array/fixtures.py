#!/usr/bin/env python3
"""Writes the programs of tests/integration/for_round_iface_inner_array
and for_round_iface_inner_array_stops (#2857), with what each prints.

  fixtures.py TESTS_DIR

An inner loop over an array of fixed size or a bounded vector in the
variable of a `for` loop over interface values reads a copy of the array
that owns what it copied, as the same loop over an array in any other
place does (#2136). for_round_iface_inner_array_memcheck.sh runs them.
"""
import os
import sys


def name(i):
    return f'name number {i} long enough for the heap'


HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var dropped: Int = 0
interface Shape {
    func retag(n: Int)
    func sweep()
}
object In {
    var pair: [String; 2]
    init(s: Int) { self.pair = [name(s), name(s + 1)] }
}
object Inner {
    var pts: [Int]
    init(s: Int) { self.pts = [s, s + 1] }
}
object Res {
    var tag: String
    init(s: Int) { self.tag = name(s) }
    drop { dropped += 1 }
}
object Dot impl Shape {
    var pair: [String; 2]
    var some: [String; <=4]
    var inn: In
    var items: [In]
    var grid: [[String; 2]; 2]
    var karr: [Inner; 2]
    var lists: [[Int]; 2]
    var res: [Res; 2]
PAD    init(s: Int) {
        self.pair = [name(s), name(s + 1)]
        self.some = [name(s), name(s + 1)]
        self.inn = In(s + 10)
        self.items = [In(s + 20), In(s + 30)]
        self.grid = [[name(s + 40), name(s + 41)], [name(s + 42), name(s + 43)]]
        self.karr = [Inner(s), Inner(s + 1)]
        self.lists = [[s, s + 1], [s + 2, s + 3]]
        self.res = [Res(s), Res(s + 1)]
PADINIT    }
    func retag(n: Int) {
        self.pair = [name(n), name(n + 1)]
        self.some = [name(n), name(n + 1), name(n + 2)]
        self.inn = In(n + 10)
        self.items[0] = In(n + 20)
        self.grid = [[name(n + 40), name(n + 41)], [name(n + 42), name(n + 43)]]
RETAG    }
    func sweep() {
SWEEP    }
}
SQ
var xs: [Shape] = [Dot(1), SECOND]
func touch(n: Int) {
    for i in range(xs.len()) { xs[i].retag(n + i) }
}
func bump(var s: Shape) { s.retag(300) }
func by_var_parameter() { bump(xs[0]) }
var fs: [func(Int) -> Void] = [touch]
'''

SQ = '''object Sq impl Shape {
    var n: Int
    init(s: Int) { self.n = s }
    func retag(n: Int) { self.n = n }
    func sweep() { }
}'''


def indent(text, n):
    return '\n'.join((' ' * n + line) if line else line for line in text.split('\n'))


def program(note, body, impl='small', retag='', sweep='', main=None, extra=''):
    """`body` is what a round does with `x`, narrowed to Dot."""
    pad = pad_init = ''
    if impl == 'large':
        pad = ''.join(f'    var p{k}: Int\n' for k in range(6))
        pad_init = ''.join(f'        self.p{k} = 0\n' for k in range(6))
    head = (HEAD.replace('PADINIT', pad_init).replace('PAD', pad)
            .replace('RETAG', indent(retag, 8) + '\n' if retag else '')
            .replace('SWEEP', indent(sweep, 8) + '\n' if sweep else '')
            .replace('SQ', '' if impl == 'only' else SQ)
            .replace('SECOND', 'Dot(5)' if impl == 'only' else 'Sq(5)'))
    if main is None:
        main = ('for x in xs {\n    if x is Dot {\n' + indent(body, 8) + '\n    }\n}\nprintln("done")')
    comment = ''.join(f'// {line}\n' for line in note.split('\n'))
    return comment + head + extra + 'func main() {\n' + indent(main, 4) + '\n}\n'


def names(*ns):
    return [name(n) for n in ns]


LOOP_UNDER_METHOD = '''for x in xs {
    if x is Dot {
        for s in x.pair {
            CHANGE
            println(s)
        }
    }
}'''

KEPT = {
    'kept_issue_as_filed': (program(
        '#2857 as filed: a function the round calls replaces the array of Strings the\n'
        'inner loop runs over. The inner loop reads the Strings the array held when\n'
        'the loop started.',
        'for s in x.pair {\n    touch(100)\n    println(s)\n}'),
        names(1, 2) + ['done']),
    'kept_bounded_vector': (program(
        '#2857: the same over a bounded vector, which the function also makes longer.\n'
        'The loop runs over the elements the vector had when it started.',
        'for s in x.some {\n    touch(100)\n    println(s)\n}\nprintln("{x.some.len()}")'),
        names(1, 2) + ['3', 'done']),
    'kept_large_implementor': (program(
        '#2857: the implementor is kept in the column of its implementor.',
        'for s in x.pair {\n    touch(100)\n    println(s)\n}\nprintln(x.pair[0])', impl='large'),
        names(1, 2, 100) + ['done']),
    'kept_only_implementor': (program(
        '#2857: the only implementor of its interface. The function changes both\n'
        'elements in every round.',
        'for s in x.pair {\n    touch(100)\n    println(s)\n}', impl='only'),
        names(1, 2, 101, 102) + ['done']),
    'kept_nested_field': (program(
        '#2857: the array lies in an object in a field of the variable.',
        'for s in x.inn.pair {\n    touch(100)\n    println(s)\n}'),
        names(11, 12) + ['done']),
    'kept_list_element': (program(
        '#2857: the array lies in an element of a list of the variable, and the\n'
        'function assigns that element.',
        'for s in x.items[0].pair {\n    touch(100)\n    println(s)\n}'),
        names(21, 22) + ['done']),
    'kept_array_of_arrays': (program(
        '#2857: an array of arrays, as a loop in a loop and as a loop over one row.',
        'for row in x.grid {\n    for s in row {\n        touch(100)\n        println(s)\n    }\n}\n'
        'for s in x.grid[1] {\n    touch(200)\n    println(s)\n}'),
        names(41, 42, 43, 44, 142, 143) + ['done']),
    'kept_ways_out_of_the_loop': (program(
        '#2857: the copy is given back on every way out of the inner loop: `break`,\n'
        '`continue`, `return`, and the end of the loop.',
        'for s in x.pair {\n    touch(100)\n    println(s)\n    break\n}\n'
        'for s in x.pair {\n    touch(200)\n    if s.len() > 0 { continue }\n    println(s)\n}\n'
        'println(first())',
        extra='func first() -> String {\n    for x in xs {\n        if x is Dot {\n'
              '            for s in x.pair {\n                touch(300)\n                return s\n'
              '            }\n        }\n    }\n    return ""\n}\n'),
        names(1, 200) + ['done']),
    'kept_two_loops': (program(
        '#2857: a second loop over the same array starts with what the first left,\n'
        'and a loop inside a loop over the same array reads what the array held\n'
        'when it started.',
        'for s in x.pair {\n    touch(100)\n    println(s)\n}\n'
        'for s in x.pair {\n    touch(200)\n    println(s)\n}\n'
        'for s in x.pair {\n    for t in x.pair {\n        touch(300)\n        println(s + " " + t)\n    }\n}'),
        names(1, 2, 100, 101) + [name(200) + ' ' + name(200), name(200) + ' ' + name(201),
                                 name(201) + ' ' + name(300), name(201) + ' ' + name(301), 'done']),
    'kept_change_before_the_loop': (program(
        '#2857: the element is changed before the inner loop starts and again in\n'
        'every round of it. The loop reads what the first change left.',
        'touch(100)\nfor s in x.pair {\n    touch(200)\n    println(s)\n}'),
        names(100, 101) + ['done']),
    'kept_var_parameter': (program(
        '#2857: the element is changed through a `var` parameter it is given to.',
        'for s in x.pair {\n    by_var_parameter()\n    println(s)\n}\nprintln(x.pair[0])'),
        names(1, 2, 300) + ['done']),
    'kept_function_value': (program(
        '#2857: the function that changes the element is read out of a list.',
        'for s in x.pair {\n    fs[0](100)\n    println(s)\n}'),
        names(1, 2) + ['done']),
    'kept_parameter_list': (program(
        '#2857: the outer loop runs over a list taken as a parameter, which is the\n'
        "caller's list.",
        '', main='run(xs)\nprintln("done")',
        extra='func run(v: [Shape]) {\n    for x in v {\n        if x is Dot {\n'
              '            for s in x.pair {\n                touch(100)\n                println(s)\n'
              '            }\n        }\n    }\n}\n'),
        names(1, 2) + ['done']),
    'kept_under_method': (program(
        '#2857: the round runs under a method of its element, and a statement of\n'
        'that method replaces the array.',
        '', sweep=LOOP_UNDER_METHOD.replace('CHANGE', 'self.pair = [name(100), name(101)]'),
        main='xs[0].sweep()\nprintln("done")'),
        names(1, 2) + ['done']),
    'kept_under_method_call': (program(
        '#2857: the round runs under a method of its element, which calls another\n'
        'method of the receiver; the implementor is kept in its column.',
        '', impl='large', sweep=LOOP_UNDER_METHOD.replace('CHANGE', 'self.retag(100)'),
        main='xs[0].sweep()\nprintln("done")'),
        names(1, 2) + ['done']),
    'kept_drop_block_elements': (program(
        '#2857: the elements have a `drop` block and own a String. The array is\n'
        'replaced as a whole: the blocks of the old elements run then, and the\n'
        'loop reads memory it still owns.',
        'for r in x.res {\n    touch(100)\n    println(r.tag)\n}\nprintln("{dropped}")',
        retag='self.res = [Res(n), Res(n + 1)]'),
        names(1, 2) + ['4', 'done']),
}

QUIET = {
    'quiet_no_change': (program(
        '#2857: a round that changes nothing but its own locals. Accepted in the\n'
        'three modes, and the loop takes no copy.',
        'for s in x.pair {\n    println(s)\n}\nfor k in x.karr {\n    println("{k.pts[0]}")\n}'),
        names(1, 2) + ['1', '2', 'done']),
}

STOPS = {
    'objects_that_own_lists': program(
        '#2857: the elements own lists, which a copy would have to clone. The loop\n'
        'pins them, and the function that replaces the array stops the program.',
        'for k in x.karr {\n    touch(100)\n    println("{k.pts[0]}")\n}',
        retag='self.karr = [Inner(n), Inner(n + 1)]'),
    'objects_that_own_lists_viewed': program(
        '#2857, the third program of the issue: the round makes a view of the list\n'
        'of the element of the inner loop.',
        'for k in x.karr {\n    val v = k.pts.view()\n    touch(100)\n    println("{v[0]}")\n}',
        retag='self.karr = [Inner(n), Inner(n + 1)]'),
    'array_of_lists': program(
        '#2857: an array of lists, under a method of the element.',
        '', impl='large',
        sweep='for x in xs {\n    if x is Dot {\n        for l in x.lists {\n'
              '            self.lists = [[7], [8]]\n            println("{l[0]}")\n        }\n    }\n}',
        main='xs[0].sweep()\nprintln("done")'),
}


def main():
    tests = sys.argv[1]
    kept = os.path.join(tests, 'integration', 'for_round_iface_inner_array')
    stops = os.path.join(tests, 'integration', 'for_round_iface_inner_array_stops')
    os.makedirs(kept, exist_ok=True)
    os.makedirs(stops, exist_ok=True)
    for group in (KEPT, QUIET):
        for fixture, (src, lines) in group.items():
            with open(os.path.join(kept, fixture + '.iron'), 'w') as f:
                f.write(src)
            with open(os.path.join(kept, fixture + '.expected'), 'w') as f:
                f.write('\n'.join(lines) + '\n')
    for fixture, src in STOPS.items():
        with open(os.path.join(stops, fixture + '.iron'), 'w') as f:
            f.write(src)
    return 0


if __name__ == '__main__':
    sys.exit(main())
