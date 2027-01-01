#!/usr/bin/env python3
"""The element a list stage hands to a function is kept for the call (#2266).

`xs.forEach(f)`, `xs.map(f)`, `xs.filter(f)` and `xs.reduce(init, f)` hand
`f` each element of the list. Where the element owns memory that the
function run does not hold itself, the stage is lowered as the `for` loop
it stands for, with an ordinary call of the function value, so the element
is kept for each call: a function that replaces the element it was handed,
where it is, reads what it was handed or is stopped by a pin.

This writes one program for every combination that makes sense of

  kind    the element type: the kinds of ../lent_parts/matrix.py, and a
          list, a map, a recursive enum, an interface value (small and
          large implementors) and an optional one; a String and an object
          of strings, which the function holds itself, as controls
  stage   forEach, map, filter, reduce
  form    the function: a lambda, a function of the program given by name,
          a function value in a binding
  place   where the list is: a global, a field of a global object, a field
          behind a `shared` handle, a parameter, the variable of a `for`
          loop over a list of lists, a local that the lambda shares, a
          global fixed array, a global bounded vector
  change  what the function does in the first round: replaces the element
          it was handed, replaces the next element, replaces or grows the
          list, changes the element where it is (per kind), replaces
          another place, or nothing; over an array also: replaces the
          element of the first round in the second, and takes the last
          element out of a bounded vector and drops or keeps it

builds each without the checker and runs it under valgrind. A program

  - never makes a memory error;
  - ends normally, or is stopped by the pin of a list;
  - is stopped ("a part of a value that is in use was released") when the
    function replaces an element with a `drop` block that the stage
    handed to it, and in no other combination (#2390);
  - is stopped ("an object that is in use was changed") when the function
    changes, where the list keeps it, an object declared `nocopy` that
    the element it was handed holds, and in no other combination (#2420);
  - is stopped ("a value that is in use was changed", #2876) when the
    function assigns to an element of a list that the element it was
    handed owns, and in no other combination;
  - when it ends normally after the element was replaced, read in the
    function what it was handed (the sum is that of the list as it was);
  - with a function that changes nothing, or another place, ends normally
    with the results a stage gives and loses no memory;
  - runs no `copy` block for the stage, and no `drop` block but that of
    the value the function replaces.

The function value itself is kept for the stage too (#2377): a second set
of programs (form `held`, change `function`, after all the others so that a
stride draws the same programs from the first set) reads the function from
a global binding, and the function, which captured a string, puts another
function in that binding in its first round. The stage goes on with the
function it read, for every kind of element, also where the loop is the
emitter's (a string, an object of strings, a list only one name reaches).

A fixed array and a bounded vector are their elements: the stage is the
`for` loop over the array (#2670). It keeps what every element owns until
the round of that element is over and holds the places of the interface
values and enums in them, so a function that replaces an element, the one
it was handed or a later one, reads what the stage was given, or is stopped
where that frees a buffer or a cell of the element's own. An element whose
round is over may be replaced, whatever it is.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept] [--verdicts]

--stride N takes every Nth program (the test suite runs one in seventeen; the
whole matrix is run by hand when the lowering of a stage is changed).

--expect-unkept is for a compiler from before the change: memory errors
and wrong results are counted and are no failures. --verdicts prints the
verdict of every program, to compare two compilers.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'lent_parts'))
import matrix as lent  # noqa: E402

PIN = lent.PIN
PRELUDE = lent.PRELUDE

KINDS = {k: (v[0].replace('@METHOD@', ''), v[1], v[2], v[3], v[4]) for k, v in lent.KINDS.items()}
KINDS.update({
    'list': ('', '[String]', 'return [name(i), name(i + 1)]', 'p[0].upper().len() + p.len()',
             ['@P@[0] = name(9)', 'for i in range(40) { @P@.push(name(i)) }']),
    'map': ('', 'Map[String, String]', '''var m = Map[String, String]()
    m.put("k", name(i))
    return m.take()''', 'p.get_or("k", "none").upper().len()',
            ['@P@.put("k", name(9))', 'for i in range(40) { @P@.put(name(i), name(i)) }']),
    'tree': ('''enum Tree { Leaf(String), Fork(Tree, Tree) }
func tree_len(t: Tree) -> Int {
    match t {
        Tree.Leaf(s) -> { return s.upper().len() }
        Tree.Fork(l, r) -> { return tree_len(l) + tree_len(r) }
    }
    return 0
}
''', 'Tree', 'return Tree.Fork(Tree.Leaf(name(i)), Tree.Leaf(name(i + 1)))', 'tree_len(p)',
             ['@P@ = Tree.Leaf("short")']),
    'interface': ('', 'Shape', 'return Circle(name(i), [i, i + 1])', 'p.area()', ['@P@ = Dot(3)']),
    'interface_large': ('''object Wide impl Shape {
    val t: String
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val f: Int
    val g: Int
    val h: Int
    readonly func area() -> Int { return self.t.upper().len() + self.a }
}
''', 'Shape', 'return Wide(name(i), i, 2, 3, 4, 5, 6, 7, 8)', 'p.area()',
                        ['@P@ = Dot(3)', '@P@ = Circle(name(9), [9])']),
    'optional_interface': ('''func shape_len(s: Shape?) -> Int {
    if s != null { return s.area() }
    return 0
}
''', 'Shape?', 'return Circle(name(i), [i, i + 1])', 'shape_len(p)', ['@P@ = null']),
    'string': ('', 'String', 'return name(i)', 'p.upper().len()', []),
    'object_strings': ('''object Pair {
    val a: String
    val b: String
}
''', 'Pair', 'return Pair(name(i), name(i + 1))', 'p.a.upper().len() + p.b.upper().len()', []),
})

# An element that holds an interface value one of whose declared
# implementors holds a part that is never copied (a `Box`, a lock, a
# `nocopy` object): no operand keep answers for it, the function is handed
# its bytes, and the stage is lowered as the loop whose round keeps the
# variable by what it owns (#2623). A filter of such a list is rejected
# (E0286: the element cannot be copied), so these kinds have no filter.
GATES = '''interface Gate {
    readonly func size() -> Int
}
object Open impl Gate {
    var t: String
    init(s: String) { self.t = s }
    readonly func size() -> Int { return self.t.upper().len() }
}
'''
SEALED = GATES + '''object Wax {
    val a: Int
}
//iron:noborrow
func wax(b: Box[Wax]) -> Int { return b.unwrap().a }
object Sealed impl Gate {
    var t: String
    var b: Box[Wax]
    init(s: String) {
        self.t = s
        self.b = Box(Wax(7))
    }
    readonly func size() -> Int { return self.t.upper().len() + wax(self.b) - 7 }
}
'''
KEEPER = '''object Keeper {
    var gate: Gate
    var n: Int
    init(i: Int) {
        self.gate = @IMPL@(name(i))
        self.n = i
    }
}
'''
KEEPER_KIND = ('Keeper', 'return Keeper(i)', 'p.gate.size() * 1000 + p.n')
NO_FILTER = set()


def gate_kind(name, decls, typ, mk, read, inplace):
    KINDS[name] = (decls, typ, mk, read, inplace)
    NO_FILTER.add(name)


# The implementor that holds the box is the value of the element.
gate_kind('gate_box', SEALED + KEEPER.replace('@IMPL@', 'Sealed'), *KEEPER_KIND,
          ['@P@.gate = Open(name(9))', '@P@.gate = Sealed(name(9))'])
# It is declared and never constructed: the type of the interface decides.
gate_kind('gate_unbuilt', SEALED + KEEPER.replace('@IMPL@', 'Open'), *KEEPER_KIND,
          ['@P@.gate = Open(name(9))'])
# A lock in the implementor.
gate_kind('gate_lock', GATES + '''object Latched impl Gate {
    var t: String
    var m: Mutex[Int]
    init(s: String) {
        self.t = s
        self.m = Mutex(7)
    }
    readonly func size() -> Int { return self.t.upper().len() }
}
''' + KEEPER.replace('@IMPL@', 'Latched'), *KEEPER_KIND,
          ['@P@.gate = Open(name(9))', '@P@.gate = Latched(name(9))'])
# An implementor that is a `nocopy` object.
gate_kind('gate_nocopy', GATES + '''nocopy object Single impl Gate {
    var t: String
    init(s: String) { self.t = s }
    readonly func size() -> Int { return self.t.upper().len() }
}
''' + KEEPER.replace('@IMPL@', 'Single'), *KEEPER_KIND,
          ['@P@.gate = Open(name(9))', '@P@.gate = Single(name(9))'])
# A large implementor beside a small one that is constructed: the value is
# kept behind a pointer in the interface value.
gate_kind('gate_wide', GATES + '''object Vault impl Gate {
    var t: String
    var b: Box[Int]
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    init(s: String) {
        self.t = s
        self.b = Box(7)
        self.c = 1
        self.d = 2
        self.e = 3
        self.f = 4
        self.g = 5
        self.h = 6
    }
    readonly func size() -> Int { return self.t.upper().len() + self.h - 6 }
}
var small: Gate = Open(name(0))
''' + KEEPER.replace('@IMPL@', 'Vault'), *KEEPER_KIND,
          ['@P@.gate = Open(name(9))', '@P@.gate = Vault(name(9))'])
# The element also owns a list: replacing it under the function stops at
# the pin, as for any element that owns one.
gate_kind('gate_list', SEALED + '''object Keeper {
    var gate: Gate
    var marks: [String]
    var n: Int
    init(i: Int) {
        self.gate = Sealed(name(i))
        self.marks = [name(i + 1)]
        self.n = i
    }
}
''', 'Keeper', 'return Keeper(i)',
          'p.gate.size() * 1000 + p.marks[0].upper().len() + p.n',
          ['@P@.gate = Open(name(9))', '@P@.marks[0] = name(9)',
           'for i in range(40) { @P@.marks.push(name(i)) }'])
# The element has a `drop` block: it runs for the value that is replaced.
gate_kind('gate_drop', SEALED + '''object Keeper {
    var gate: Gate
    var n: Int
    init(i: Int) {
        self.gate = Sealed(name(i))
        self.n = i
    }
    drop { drops = drops + 1 }
}
''', *KEEPER_KIND, ['@P@.gate = Open(name(9))'])
# The interface value deeper in the element: in an object in a field, in
# an optional, in a fixed array, in the payload of an enum (a list cannot
# hold tuples, E0202).
gate_kind('gate_nested', SEALED + KEEPER.replace('@IMPL@', 'Sealed') + '''object Yard {
    var k: Keeper
    var tag: String
    init(i: Int) {
        self.k = Keeper(i)
        self.tag = name(i + 1)
    }
}
''', 'Yard', 'return Yard(i)', 'p.k.gate.size() * 1000 + p.tag.upper().len() + p.k.n',
          ['@P@.k.gate = Open(name(9))', '@P@.k = Keeper(9)', '@P@.tag = name(9)'])
gate_kind('gate_optional', SEALED + KEEPER.replace('@IMPL@', 'Sealed') + '''func keeper_len(k: Keeper?) -> Int {
    if k != null { return k.gate.size() * 1000 + k.n }
    return 0
}
''', 'Keeper?', 'return Keeper(i)', 'keeper_len(p)', ['@P@ = null'])
gate_kind('gate_array', SEALED + '''object Keeper {
    var gates: [Gate; 2]
    var n: Int
    init(i: Int) {
        self.gates = [Sealed(name(i)), Open(name(i + 1))]
        self.n = i
    }
}
''', 'Keeper', 'return Keeper(i)',
          'p.gates[0].size() * 1000 + p.gates[1].size() + p.n',
          ['@P@.gates[0] = Open(name(9))', '@P@.gates[1] = Sealed(name(9))'])
gate_kind('gate_enum', SEALED + '''enum Post { Shut, Held(Gate, Int) }
func post_len(p: Post) -> Int {
    match p {
        Post.Held(g, n) -> { return g.size() * 1000 + n }
        Post.Shut -> { return 0 }
    }
    return 0
}
''', 'Post', 'return Post.Held(Sealed(name(i)), i)', 'post_len(p)', ['@P@ = Post.Shut'])

# An element with a part that is never copied in its own bytes (a `Box`,
# a lock, a channel, a `nocopy` object), alone or beside an interface
# value with such an implementor, and an element that is that interface
# value. In a list the function is lent such an element where it lies and
# reads the element as it is (LENT: the sum is not compared after the
# element was replaced). A fixed array or a bounded vector is its
# elements: nothing is lent where it lies, the stage keeps the bytes it
# read by what they own and loops over those, so the function reads what
# the stage was given or is stopped, as for every other array (#2623).
LENT = set()
# Kinds with a part whose release runs code or gives a resource back (a
# lock, a channel, a `nocopy` object, an element with a `drop` block), in
# the element or in an implementor: replacing such a part while the
# element is lent stops the program (#2390).
RELEASES = {'gate_lock', 'gate_nocopy', 'gate_drop'}


def released_allowed(name):
    kind, place, change = name.split('-')[0], name.split('-')[-2], name.split('-')[-1]
    # An array is in use element by element for the whole stage: an
    # element with a `drop` block that the stage has not handed out yet
    # is guarded as the one it handed out.
    if kind.startswith('object_drop_block') and place in ('fixed', 'bounded') and change == 'next':
        return True
    return lent.released_allowed(name) or (kind in RELEASES and change not in ('other', 'none'))

HANDED = 'pop() of an element that is in use'


def guarded_allowed(name):
    """The element replaced or taken out has a `drop` block and the stage,
    over an array, has still to read it: the one it handed out or a later
    one, never one it is done with."""
    kind, place, change = name.split('-')[0], name.split('-')[-2], name.split('-')[-1]
    return (place in ('fixed', 'bounded') and change in ('replace', 'next', 'pop', 'popkeep') and
            (kind.startswith('object_drop_block') or kind in ('gate_drop', 'part_nocopy_drop')))


# An element that holds an object declared `nocopy` in its own bytes is
# handed to the function as the bytes it had (#2420), and the object is
# recorded where the list keeps it: a function that changes it there is
# stopped, in every stage, form and place. An element that is such an
# object is lent where it lies by a list, whose function sees the change;
# an array of fixed size gives its function the bytes the stage read, and
# the change stops the program there too (#3042).
CHANGED = 'an object that is in use was changed'


def changed_required(name):
    kind, place, change = name.split('-')[0], name.split('-')[-2], name.split('-')[-1]
    return change == 'inplace0' and (kind == 'part_nocopy_field' or
                                     place == 'fixed' and kind in ('part_nocopy', 'part_nocopy_drop'))


TAGGED = ('Keeper', 'return Keeper(i)', 'p.t.upper().len() * 1000 + p.n')


def written_required(name):
    """The function assigns to an element of a list that the element it was
    handed owns (#2876): its plain fields are read as they were and the list
    is not copied, so the program stops."""
    kind, change = name.split('-')[0], name.split('-')[-1]
    if not change.startswith('inplace') or kind not in KINDS:
        return False
    return lent.writes_element(KINDS[kind][0], KINDS[kind][4][int(change[len('inplace'):])])


def must_run(name):
    """Over an array: nothing the program may replace stops the stage."""
    kind, place, change = name.split('-')[0], name.split('-')[-2], name.split('-')[-1]
    if place not in ('fixed', 'bounded'):
        return False
    return (change == 'finished' or change in ('replace', 'next') and
            kind in ('gate_itself', 'gate_box', 'gate_unbuilt', 'gate_wide', 'gate_nested', 'gate_optional',
                     'gate_array', 'gate_enum', 'interface', 'interface_large', 'optional_interface',
                     'tree', 'enum_list'))


def part_kind(name, decls, typ, mk, read, inplace, lent=True, releases=True):
    gate_kind(name, decls, typ, mk, read, inplace)
    if lent:
        LENT.add(name)
    if releases:
        RELEASES.add(name)


def tagged(field, value, more=''):
    return f'''object Keeper {{
    var t: String
    var n: Int
    var {field}{more}
    init(i: Int) {{
        self.t = name(i)
        self.n = i
        self.{field.split(':')[0]} = {value}
    }}
}}
'''


part_kind('part_box', tagged('b: Box[Int]', 'Box(3)'), *TAGGED, ['@P@.t = name(9)'], lent=False,
          releases=False)
part_kind('part_lock', tagged('m: Mutex[Int]', 'Mutex(3)'), *TAGGED, ['@P@.t = name(9)'])
part_kind('part_channel', tagged('c: Channel[Int]', 'Channel(2)'), *TAGGED, ['@P@.t = name(9)'])
part_kind('part_nocopy', '''nocopy object Keeper {
    var t: String
    var n: Int
    init(i: Int) {
        self.t = name(i)
        self.n = i
    }
}
''', *TAGGED, ['@P@.t = name(9)'])
part_kind('part_nocopy_drop', '''nocopy object Keeper {
    var t: String
    var n: Int
    init(i: Int) {
        self.t = name(i)
        self.n = i
    }
    drop { drops = drops + 1 }
}
''', *TAGGED, ['@P@.t = name(9)'])
part_kind('part_nocopy_field', '''nocopy object Core {
    var t: String
    init(i: Int) { self.t = name(i) }
}
object Keeper {
    var c: Core
    var n: Int
    init(i: Int) {
        self.c = Core(i)
        self.n = i
    }
}
''', 'Keeper', 'return Keeper(i)', 'p.c.t.upper().len() * 1000 + p.n', ['@P@.c.t = name(9)'])
part_kind('part_gate_box', SEALED + '''object Keeper {
    var gate: Gate
    var n: Int
    var b: Box[Int]
    init(i: Int) {
        self.gate = Sealed(name(i))
        self.n = i
        self.b = Box(3)
    }
}
''', *KEEPER_KIND, ['@P@.gate = Open(name(9))', '@P@.gate = Sealed(name(9))'],
          releases=False)
part_kind('part_gate_lock', SEALED + '''object Keeper {
    var gate: Gate
    var n: Int
    var m: Mutex[Int]
    init(i: Int) {
        self.gate = Sealed(name(i))
        self.n = i
        self.m = Mutex(3)
    }
}
''', *KEEPER_KIND, ['@P@.gate = Open(name(9))', '@P@.gate = Sealed(name(9))'])
# The element is the interface value itself.
part_kind('gate_itself', SEALED, 'Gate', 'return Sealed(name(i))', 'p.size()',
          ['@P@ = Open(name(9))'], lent=False, releases=False)

STAGES = ['forEach', 'map', 'filter', 'reduce']
FORMS = ['lambda', 'named', 'value']
PLACES = ['global', 'field', 'handle', 'param', 'for', 'shared_local', 'fixed', 'bounded']
CHANGES = ['replace', 'next', 'list_replace', 'list_grow', 'inplace0', 'inplace1', 'other', 'none']


def program(kind, stage, form, place, change):
    """The text of one program, or None when the combination is not one."""
    decls, typ, mk, read, inplace = KINDS[kind]
    # Every form over a global list; elsewhere the lambda, which is what
    # the stage is given in practice.
    if place != 'global' and form != 'lambda':
        return None
    if kind in NO_FILTER and stage == 'filter':
        return None
    # A fixed array has forEach, map and reduce; its elements are in the
    # array, which neither grows nor is replaced as a list is.
    if place == 'fixed' and (stage == 'filter' or change in ('list_replace', 'list_grow')):
        return None
    # A bounded vector: the element handed over or the next one replaced,
    # or nothing.
    if place == 'bounded' and change not in ('replace', 'next', 'finished', 'pop', 'popkeep', 'none'):
        return None
    # The element of a round that is over, which an array lets go (#2670).
    if change == 'finished' and place not in ('fixed', 'bounded'):
        return None
    # The last element, which the first round has not read, leaves the
    # vector: it is released, or kept by another name.
    if change in ('pop', 'popkeep') and place != 'bounded':
        return None
    lst = {'global': 'xs', 'field': 'h.v', 'handle': 'k.v', 'param': 'xs', 'for': 'rows[0]',
           'shared_local': 'ys', 'fixed': 'fx', 'bounded': 'bv'}[place]
    used = {'param': 'ps', 'for': 'row'}.get(place, lst)
    if change in ('replace', 'finished'):
        chg = f'{lst}[0] = mk(5)'
    elif change == 'next':
        chg = f'{lst}[1] = mk(5)'
    elif change == 'list_replace':
        chg = f'{lst} = [mk(5)]'
    elif change == 'list_grow':
        chg = f'for i in range(40) {{ {lst}.push(mk(i)) }}'
    elif change == 'pop':
        chg = f'{lst}.pop()'
    elif change == 'popkeep':
        chg = f'spare = {lst}.pop()'
    elif change == 'other':
        chg = 'spare = mk(5)'
    elif change == 'none':
        chg = ''
    else:
        n = int(change[len('inplace'):])
        if n >= len(inplace):
            return None
        chg = inplace[n].replace('@P@', f'{lst}[0]')
    # A local of main is changed by the lambda that shares it.
    inline = place == 'shared_local'
    step = ''
    if chg:
        at = 1 if change == 'finished' else 0
        step = f'        if round == {at} {{ {chg if inline else "chg()"} }}\n'
    ret, params, sig = '', f'p: {typ}', 'Void'
    if stage == 'map':
        ret, sig = '        return name(round)\n', 'String'
    elif stage == 'filter':
        ret, sig = '        return true\n', 'Bool'
    elif stage == 'reduce':
        ret, params, sig = '        return a + "x"\n', f'a: String, p: {typ}', 'String'
    body = f'{step}        round += 1\n        got += {read}\n{ret}'
    lam = f'func({params}){"" if sig == "Void" else " -> " + sig} {{\n{body}    }}'
    out = [PRELUDE, decls]
    out.append(f'func mk(i: Int) -> {typ} {{\n    {mk}\n}}\n')
    out.append(f'func rd(p: {typ}) -> Int {{ return {read} }}\n')
    out.append(f'var spare: {typ} = mk(7)\nvar got = 0\nvar round = 0\n')
    if place in ('global', 'param'):
        out.append(f'var xs: [{typ}] = []\n')
    elif place in ('field', 'handle'):
        out.append(f'object Holder {{\n    var v: [{typ}]\n    init() {{ self.v = [mk(1), mk(2)] }}\n}}\n')
        out.append('var h = Holder()\n' if place == 'field' else 'var k = shared Holder()\n')
    elif place == 'for':
        out.append(f'var rows: [[{typ}]] = []\n')
    elif place == 'fixed':
        out.append(f'var fx: [{typ}; 2] = [mk(1), mk(2)]\n')
    elif place == 'bounded':
        out.append(f'var bv: [{typ}; <=4] = []\n')
    if not inline:
        out.append(f'func chg() {{\n    {chg}\n}}\n')
    if form == 'named':
        out.append(f'func each({params}){"" if sig == "Void" else " -> " + sig} {{\n{body}}}\n')
        fn = 'each'
    elif form == 'value':
        fn = 'f'
    else:
        fn = lam
    if stage == 'forEach':
        run = f'{used}.forEach({fn})'
        after = ''
    elif stage == 'map':
        run = f'val r = {used}.map({fn})'
        after = '    if r.len() != 2 or r[1].len() != name(2).len() { got = -1 }\n'
    elif stage == 'filter':
        run = f'val r = {used}.filter({fn})'
        after = '    if r.len() != 2 { got = -1 }\n'
        if change in ('other', 'none'):
            after += '    if rd(r[0]) + rd(r[1]) != want { got = -2 }\n'
    else:
        run = f'val r = {used}.reduce("", {fn})'
        after = '    if r != "xx" { got = -1 }\n'
    # No block of the program runs for a stage: no `copy` block, and no
    # `drop` block but that of the one value the function replaces. (A
    # filter copies what it keeps, which is the copy the program asked
    # for.)
    before = ''
    if stage != 'filter' and change not in ('list_replace', 'list_grow'):
        before = 'val copied = copies\n    val dropped = drops\n    '
        after += ('    if copies != copied { println("a copy block ran") }\n'
                  '    if drops > dropped + 1 { println("a drop block ran for the stage") }\n')
    run = before + run
    compared = change in ('replace', 'finished', 'pop', 'popkeep', 'other', 'none')
    # Lent where it lies in a list: the function reads the new element.
    if kind in LENT and change == 'replace' and place not in ('fixed', 'bounded'):
        compared = False
    check = ('    if got == want { println("ok") } else { println("WRONG {got} {want}") }\n'
             if compared else '    println("done")\n')
    main = ['func main() {\n', '    val want = rd(mk(1)) + rd(mk(2))\n']
    if place in ('global', 'param'):
        main.append('    xs.push(mk(1))\n    xs.push(mk(2))\n')
    elif place == 'for':
        main.append('    rows.push([mk(1), mk(2)])\n')
    elif place == 'bounded':
        main.append('    bv.push(mk(1))\n    bv.push(mk(2))\n')
    elif place == 'shared_local':
        main.append(f'    var ys: [{typ}] = [mk(1), mk(2)]\n')
    if form == 'value':
        main.append(f'    val f = {lam}\n')
    if place == 'param':
        out.append(f'func walk(ps: [{typ}], want: Int) {{\n    {run}\n{after}{check}}}\n')
        main.append('    walk(xs, want)\n')
    elif place == 'for':
        inner = (run + '\n' + after + check).replace('\n    ', '\n        ')
        main.append(f'    for row in rows {{\n        {inner}    }}\n')
    else:
        main.append(f'    {run}\n{after}{check}')
    main.append('}\n')
    return ''.join(out) + ''.join(main)


def held_program(kind, stage, place):
    """The function is read from a global binding and replaces it (#2377)."""
    decls, typ, mk, read, _ = KINDS[kind]
    if (place == 'fixed' or kind in NO_FILTER) and stage == 'filter':
        return None
    used = {'global': 'xs', 'field': 'h.v', 'handle': 'k.v', 'param': 'ps', 'for': 'row',
            'shared_local': 'ys', 'fixed': 'fx', 'bounded': 'bv'}[place]
    ret, params, sig, ftype = '', f'p: {typ}', 'Void', f'func({typ}) -> Void'
    if stage == 'map':
        ret, sig, ftype = '        return name(round)\n', 'String', f'func({typ}) -> String'
    elif stage == 'filter':
        ret, sig, ftype = '        return true\n', 'Bool', f'func({typ}) -> Bool'
    elif stage == 'reduce':
        ret, params, sig = '        return a + "x"\n', f'a: String, p: {typ}', 'String'
        ftype = f'func(String, {typ}) -> String'
    arrow = '' if sig == 'Void' else ' -> ' + sig
    # The function that takes the place of the one that is running: the
    # stage never runs it.
    other = f'func({params}){arrow} {{\n        got = -100\n{ret}    }}'
    out = [PRELUDE, decls]
    out.append(f'func mk(i: Int) -> {typ} {{\n    {mk}\n}}\n')
    out.append(f'func rd(p: {typ}) -> Int {{ return {read} }}\n')
    out.append('var got = 0\nvar round = 0\n')
    out.append(f'var fv: {ftype} = {other}\n')
    out.append(f'func swap_fv() {{\n    fv = {other}\n}}\n')
    # The function the stage is given owns what it captured.
    out.append(f'func first(tag: String) -> {ftype} {{\n    return func({params}){arrow} {{\n'
               f'        if round == 0 {{ swap_fv() }}\n        round += 1\n'
               f'        got += {read} + tag.upper().len() - name(3).len()\n{ret}    }}\n}}\n')
    if place in ('global', 'param'):
        out.append(f'var xs: [{typ}] = []\n')
    elif place in ('field', 'handle'):
        out.append(f'object Holder {{\n    var v: [{typ}]\n    init() {{ self.v = [mk(1), mk(2)] }}\n}}\n')
        out.append('var h = Holder()\n' if place == 'field' else 'var k = shared Holder()\n')
    elif place == 'for':
        out.append(f'var rows: [[{typ}]] = []\n')
    elif place == 'fixed':
        out.append(f'var fx: [{typ}; 2] = [mk(1), mk(2)]\n')
    elif place == 'bounded':
        out.append(f'var bv: [{typ}; <=4] = []\n')
    if stage == 'forEach':
        run, after = f'{used}.forEach(fv)', ''
    elif stage == 'map':
        run = f'val r = {used}.map(fv)'
        after = '    if r.len() != 2 or r[1].len() != name(2).len() { got = -1 }\n'
    elif stage == 'filter':
        run = f'val r = {used}.filter(fv)'
        after = '    if r.len() != 2 { got = -1 }\n    if rd(r[0]) + rd(r[1]) != want { got = -2 }\n'
    else:
        run = f'val r = {used}.reduce("", fv)'
        after = '    if r != "xx" { got = -1 }\n'
    check = '    if got == want { println("ok") } else { println("WRONG {got} {want}") }\n'
    main = ['func main() {\n', '    val want = rd(mk(1)) + rd(mk(2))\n']
    if place in ('global', 'param'):
        main.append('    xs.push(mk(1))\n    xs.push(mk(2))\n')
    elif place == 'for':
        main.append('    rows.push([mk(1), mk(2)])\n')
    elif place == 'bounded':
        main.append('    bv.push(mk(1))\n    bv.push(mk(2))\n')
    elif place == 'shared_local':
        main.append(f'    var ys: [{typ}] = [mk(1), mk(2)]\n')
    main.append('    fv = first(name(3))\n')
    if place == 'param':
        out.append(f'func walk(ps: [{typ}], want: Int) {{\n    {run}\n{after}{check}}}\n')
        main.append('    walk(xs, want)\n')
    elif place == 'for':
        inner = (run + '\n' + after + check).replace('\n    ', '\n        ')
        main.append(f'    for row in rows {{\n        {inner}    }}\n')
    else:
        main.append(f'    {run}\n{after}{check}')
    main.append('}\n')
    return ''.join(out) + ''.join(main)


def cases():
    for kind in KINDS:
        for stage in STAGES:
            for form in FORMS:
                for place in PLACES:
                    for change in CHANGES:
                        text = program(kind, stage, form, place, change)
                        if text is not None:
                            yield f'{kind}-{stage}-{form}-{place}-{change}', text
    # After the others: a stride draws what it drew before from those.
    for kind in KINDS:
        for stage in STAGES:
            for place in PLACES:
                text = held_program(kind, stage, place)
                if text is not None:
                    yield f'{kind}-{stage}-held-{place}-function', text
    for kind in KINDS:
        for stage in STAGES:
            for place in ('fixed', 'bounded'):
                for change in ('finished', 'pop', 'popkeep'):
                    text = program(kind, stage, 'lambda', place, change)
                    if text is not None:
                        yield f'{kind}-{stage}-lambda-{place}-{change}', text


def run_one(ironc, work, name, text):
    src = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(text)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], cwd=work, capture_output=True,
                           text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'build-timeout', ''
    if b.returncode != 0:
        return name, 'build', (b.stdout + b.stderr)[-2000:]
    quiet = name.endswith('-other') or name.endswith('-none')
    cmd = ['valgrind', '-q', '--error-exitcode=77']
    if quiet:
        cmd += ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect']
    cmd.append(exe)
    try:
        r = subprocess.run(cmd, cwd=work, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'run-timeout', ''
    finally:
        for path in (exe,):
            try:
                os.remove(path)
            except OSError:
                pass
    if any(line.startswith('==') for line in r.stderr.splitlines()):
        return name, 'memory', r.stderr[-3000:]
    if r.returncode in (134, -6) and PIN in r.stderr:
        return name, 'quiet-stopped' if quiet else 'stopped', r.stderr[-500:]
    if r.returncode in (134, -6) and lent.RELEASED in r.stderr:
        return name, 'released' if released_allowed(name) else 'released-wrongly', r.stderr[-500:]
    # The loop of an array guards each element until it was read (#2670).
    if r.returncode in (134, -6) and (lent.GUARD in r.stderr or HANDED in r.stderr):
        return name, 'released' if guarded_allowed(name) else 'released-wrongly', r.stderr[-500:]
    if r.returncode in (134, -6) and CHANGED in r.stderr:
        return name, 'changed' if changed_required(name) else 'changed-wrongly', r.stderr[-500:]
    if r.returncode in (134, -6) and lent.WRITTEN in r.stderr:
        return name, 'written' if written_required(name) else 'written-wrongly', r.stderr[-500:]
    if r.returncode != 0:
        return name, 'failed', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
    if changed_required(name) or written_required(name):
        return name, 'not-stopped', r.stdout[-500:]
    last = r.stdout.strip().splitlines()[-1:] or ['']
    if 'a copy block ran' in r.stdout or 'a drop block ran' in r.stdout:
        return name, 'block', r.stdout[-500:]
    if last[0] not in ('ok', 'done'):
        return name, 'wrong', r.stdout[-500:]
    return name, 'clean', ''


def main():
    args = sys.argv[1:]
    jobs, only, expect_unkept, listing, stride = 4, None, False, False, 1
    verdicts = False
    pos = []
    i = 0
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--expect-unkept':
            expect_unkept = True; i += 1
        elif args[i] == '--list':
            listing = True; i += 1
        elif args[i] == '--verdicts':
            verdicts = True; i += 1
        else:
            pos.append(args[i]); i += 1
    todo = [(n, t) for n, t in cases() if only is None or only in n]
    todo = ([c for c in todo if '-held-' not in c[0]][::stride] +
            [c for c in todo if '-held-' in c[0]][::stride])
    if listing:
        for n, _ in todo:
            print(n)
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('stage_keep_matrix SKIPPED (no valgrind)')
        return 0
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: run_one(ironc, work, c[0], c[1]), todo))
    counts = {}
    bad = 0
    for name, verdict, detail in results:
        counts[verdict] = counts.get(verdict, 0) + 1
        if verdicts:
            print(f'verdict {name} {verdict}')
        if must_run(name) and verdict != 'clean' and not expect_unkept:
            verdict = f'{verdict}, and has to run'
        ok = (verdict in ('clean', 'stopped', 'released', 'changed', 'written') or
              (expect_unkept and verdict in ('memory', 'wrong')))
        if not ok:
            bad += 1
            print(f'FAIL {name}: {verdict}\n{detail}')
        elif expect_unkept and verdict in ('memory', 'wrong'):
            print(f'unkept {name}: {verdict}')
    summary = ', '.join(f'{v} {k}' for k, v in sorted(counts.items()))
    if bad:
        print(f'stage_keep_matrix FAILED ({len(results)} programs: {summary})')
        return 1
    print(f'stage_keep_matrix OK ({len(results)} programs: {summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
