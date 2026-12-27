#!/usr/bin/env python3
"""A part of a temporary that a statement reads after the temporary was
made: the subject of a `match`, the value an `is` or a null test looks at,
what a `for` loop runs over, the receiver of a method (#2913).

A temporary lives until the statement that reads from it is done; a
`match` subject that is a temporary, and the value a loop runs over, live
until the match or the loop is left (manual, sections 6.1 and 6.9). This
writes one program for every combination that makes sense of

  kind      what the part is: an enum whose payload is a String (bound by
            value), an enum whose payload is an object that owns a list
            (viewed where it lies), an enum whose payload is a list, an
            interface value, an optional object, an object that owns a
            String and a list, a list of such objects; and the same with a
            `nocopy` object (a `drop` block) in the payload, the
            implementor or the object
  way       how the part is reached from the temporary: the temporary
            itself (a call, a construction, a list literal); the subscript and
            `get` of a list literal and of a list a call returns; a field
            of an object built where the statement is written and of one a
            call returns; the subscript and `get` of a list in a field of
            either; the field, the subscript and `get` of a list in a field
            of an object behind a `shared` handle made where the statement
            is written; `get` of a map a call returns; an element of an
            array of fixed size or a bounded vector a call returns, and of
            an array in a field of an object a call returns or a `try`
            gives; and, for comparison, a local list. For a `match` alone,
            also the starts of #3142: an element of a view of a list or an
            array in a temporary (`view()`, a slice, a view a call hands on);
            a part of the object in a `Box`, a local one and one a call
            returns, behind the pointer `unwrap()` or a function returns; a
            part of an object made with `heap` in the subject
  consumer  who reads it: a `match` on the enum (statement and value), a
            `match` on the type of the interface value, `is`, a null test,
            a method call, a field read, a `for` loop over a list in it or
            over it, a binding, a tuple that is taken apart, an argument, a
            statement that only names it, and an argument, a receiver and a
            null test evaluated ahead of a `try` in the same statement

and requires of every program `ironc check` accepts in the default mode

  - it builds in the default mode and with `--release`, runs to its end
    and prints the value read once;
  - valgrind reports no invalid read, write or free and no lost block;
  - every `drop` block runs once for each `nocopy` object the program
    makes, and after the line the statement prints;
  - a `heap` object made in the subject is made once and, since nothing
    frees it, none of its `drop` blocks runs (manual, 6.2);
  - a cell that held() names still ends as it did: the open issue it waits
    for is named there.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--release-only] [--default-only]

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the lifetime of a temporary changes).
--expect-open is for a compiler from before #2913: a program that fails is
counted and is no failure. --verdicts prints how each program ends.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


def name_of(i):
    return 'name number %d long enough for the heap' % i


NAME_LEN = len(name_of(1))

PRELUDE = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

RES = '''nocopy object Res {
    var n: Int
    var label: String
    init(i: Int) {
        self.n = i
        self.label = name(i)
    }
    drop { println("drop {self.n}") }
}
'''

TAGGED = '''object Tagged {
    var tag: String
    var ss: [String]
    var n: Int
    init(i: Int) {
        self.tag = name(i)
        self.ss = [name(i), name(i + 1)]
        self.n = i
    }
    readonly func size() -> Int { return self.tag.len() + self.ss[1].len() + self.n }
}
'''
TAGGED_SIZE = lambda i: 2 * NAME_LEN + i

HELD = RES + '''object Held {
    var r: Res
    var ss: [String]
    var n: Int
    init(i: Int) {
        self.r = Res(i)
        self.ss = [name(i), name(i + 1)]
        self.n = i
    }
    readonly func size() -> Int { return self.r.label.len() + self.ss[1].len() + self.n }
}
'''

# kind: declarations, the type T of the part, the expression that makes
#       part i, the value consumers read from part i, the class of
#       consumers it takes, and how many `nocopy` objects part i holds
KINDS = {
    'enum_string': ('enum Shape { Circle(String), Sq(Int, String) }\n', 'Shape',
                    lambda i: 'Shape.Sq(%d, name(%d))' % (i, i), lambda i: i + NAME_LEN,
                    'enum', 0),
    'enum_object': (TAGGED + 'enum Slot { Full(Tagged), Empty }\n', 'Slot',
                    lambda i: 'Slot.Full(Tagged(%d))' % i, TAGGED_SIZE, 'enum', 0),
    'enum_list': ('enum Rows { Some([String]), Nothing }\n', 'Rows',
                  lambda i: 'Rows.Some([name(%d), name(%d)])' % (i, i), lambda i: 2 * NAME_LEN,
                  'enum', 0),
    'enum_nocopy': (RES + 'enum Hold { Got(Res), Lost }\n', 'Hold',
                    lambda i: 'Hold.Got(Res(%d))' % i, lambda i: i + NAME_LEN, 'enum', 1),
    'interface': (TAGGED + '''interface Sized { readonly func size() -> Int }
object Square impl Sized {
    var label: String
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.n = i
    }
    readonly func size() -> Int { return self.label.len() + self.n }
}
object Round impl Sized {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func size() -> Int { return self.n }
}
func shape(i: Int) -> Sized { return Square(i) }
''', 'Sized', lambda i: 'shape(%d)' % i, lambda i: i + NAME_LEN, 'interface', 0),
    'interface_nocopy': (RES + '''interface Sized { readonly func size() -> Int }
nocopy object Square impl Sized {
    var r: Res
    var n: Int
    init(i: Int) {
        self.r = Res(i)
        self.n = i
    }
    readonly func size() -> Int { return self.r.label.len() + self.n }
}
object Round impl Sized {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func size() -> Int { return self.n }
}
func shape(i: Int) -> Sized { return Square(i) }
''', 'Sized', lambda i: 'shape(%d)' % i, lambda i: i + NAME_LEN, 'interface', 1),
    'optional': (TAGGED + 'func maybe(i: Int) -> Tagged? { return Tagged(i) }\n', 'Tagged?',
                 lambda i: 'maybe(%d)' % i, TAGGED_SIZE, 'optional', 0),
    'object': (TAGGED, 'Tagged', lambda i: 'Tagged(%d)' % i, TAGGED_SIZE, 'object', 0),
    'object_nocopy': (HELD, 'Held', lambda i: 'Held(%d)' % i, lambda i: 2 * NAME_LEN + i,
                      'object', 1),
    'row': (TAGGED, '[Tagged]', lambda i: '[Tagged(%d), Tagged(%d)]' % (i, i), TAGGED_SIZE,
            'row', 0),
}

LIST = '''func mk() -> [T] {
    var r: [T] = []
    r.push(NEW0)
    r.push(NEW1)
    return r.take()
}
'''
PAIR = '''object Pair {
    var a: T
    var b: T
    init() {
        self.a = NEW0
        self.b = NEW1
    }
}
func pair() -> Pair { return Pair() }
'''
CRATE = LIST + '''object Crate {
    var xs: [T]
    init() { self.xs = mk() }
}
func crate() -> Crate { return Crate() }
'''
MAP = '''func table() -> Map[Int, T] {
    var m: Map[Int, T] = Map()
    m.put(0, NEW0)
    m.put(1, NEW1)
    return m.take()
}
'''
LOCAL = LIST
FIXED = 'func fixed() -> [T; 2] { return [NEW0, NEW1] }\n'
BOUNDED = 'func bounded() -> [T; <=3] { return [NEW0, NEW1] }\n'
RACK = '''object Rack {
    var cells: [T; 2]
    init() { self.cells = [NEW0, NEW1] }
}
func rack() -> Rack { return Rack() }
func tried() -> Result[Rack, String] { return Result.Ok(Rack()) }
'''

BOX = PAIR.replace('func pair() -> Pair { return Pair() }', '') + CRATE + '''func boxed() -> Box[Pair] { return Box(Pair()) }
func inside(k: Int, b: Box[Pair]) -> *unchecked Pair { return b.unwrap() }
func boxed_crate() -> Box[Crate] { return Box(Crate()) }
'''
# Named as a lock guard of the standard library is, and it owns the box.
GUARD = BOX + '''nocopy object PairGuard {
    val b: Box[Pair]
    init() { self.b = boxed() }
}
func guarded(g: PairGuard) -> *unchecked Pair { return g.b.unwrap() }
'''
SAME = 'func same(v: View[T], k: Int) -> View[T] { return v }\n'
COUNTED = '''func counted(k: Int) -> Int {
    println("made")
    return k
}
object Chest {
    var a: T
    var b: T
    var xs: [T]
    var k: Int
    init(k: Int) {
        self.a = NEW0
        self.b = NEW1
        self.xs = [NEW0, NEW1]
        self.k = k
    }
}
'''

# way: declarations, the part (part 1 of two the temporary holds), how
#      many parts the temporary holds, and statements before the consumer
WAYS = {
    'made': ('', 'NEW1', 1, ''),
    'literal_index': ('', '[NEW0, NEW1][1]', 2, ''),
    'literal_get': ('', '[NEW0, NEW1].get(1)', 2, ''),
    'call_index': (LIST, 'mk()[1]', 2, ''),
    'call_get': (LIST, 'mk().get(1)', 2, ''),
    'construct_field': (PAIR, 'Pair().b', 2, ''),
    'call_field': (PAIR, 'pair().b', 2, ''),
    'construct_list_index': (CRATE, 'Crate().xs[1]', 2, ''),
    'construct_list_get': (CRATE, 'Crate().xs.get(1)', 2, ''),
    'call_list_index': (CRATE, 'crate().xs[1]', 2, ''),
    'call_list_get': (CRATE, 'crate().xs.get(1)', 2, ''),
    'shared_field': (PAIR, '(shared Pair()).b', 2, ''),
    'shared_list_index': (CRATE, '(shared Crate()).xs[1]', 2, ''),
    'shared_list_get': (CRATE, '(shared Crate()).xs.get(1)', 2, ''),
    'map_get': (MAP, 'table().get(1)', 2, ''),
    'fixed_index': (FIXED, 'fixed()[1]', 2, ''),
    'bounded_index': (BOUNDED, 'bounded()[1]', 2, ''),
    'fixed_field_index': (RACK, 'rack().cells[1]', 2, ''),
    'tried_field_index': (RACK, '(try tried()).cells[1]', 2, ''),
    'local_index': (LOCAL, 'xs[1]', 2, 'val xs = mk()'),
    'view_index': (CRATE, 'crate().xs.view()[1]', 2, ''),
    'view_computed_index': (CRATE + 'func at(k: Int) -> Int { return k }\n', 'crate().xs.view()[at(1)]', 2, ''),
    'view_slice_index': (CRATE, 'crate().xs.view().slice(1, 2)[0]', 2, ''),
    'view_of_list_index': (LIST, 'mk().view()[1]', 2, ''),
    'view_of_fixed_index': (RACK, 'rack().cells.view()[1]', 2, ''),
    'view_given_back_index': (CRATE + SAME, 'same(crate().xs.view(), 1)[1]', 2, ''),
    'view_shared_index': (CRATE, '(shared Crate()).xs.view()[1]', 2, ''),
    'local_box_field': (BOX, 'held.unwrap().b', 2, 'val held = boxed()'),
    'local_box_list_index': (BOX, 'held.unwrap().xs[1]', 2, 'val held = boxed_crate()'),
    'box_field': (BOX, 'boxed().unwrap().b', 2, ''),
    'box_list_index': (BOX, 'boxed_crate().unwrap().xs[1]', 2, ''),
    'box_list_get': (BOX, 'boxed_crate().unwrap().xs.get(1)', 2, ''),
    'box_view_index': (BOX, 'boxed_crate().unwrap().xs.view()[1]', 2, ''),
    'pointer_of_call_field': (BOX, 'inside(0, boxed()).b', 2, ''),
    'pointer_of_guard_field': (GUARD, 'guarded(PairGuard()).b', 2, ''),
    'heap_field': (COUNTED, '(heap Chest(counted(1))).b', 4, ''),
    'heap_list_index': (COUNTED, '(heap Chest(counted(1))).xs[1]', 4, ''),
    'heap_list_get': (COUNTED, '(heap Chest(counted(1))).xs.get(1)', 4, ''),
    'heap_view_index': (COUNTED, '(heap Chest(counted(1))).xs.view()[1]', 4, ''),
}
# Only a `match` binds what its subject starts at (#3142).
MATCH_WAYS = ('view_', 'local_box_', 'box_', 'pointer_', 'heap_')

# consumer: the class of kind it takes, top-level declarations, the
#           statements (P is the part, V(x) the value read from x, N the
#           value expected), whether the line is printed before the
#           temporary may end
CONSUMERS = {
    'match': ('enum', '', 'match @P {\n    @PAT -> println("v {@V(x)}")\n    else -> println("other")\n}', True),
    'match_value': ('enum', '', 'val n = match @P {\n    @PAT -> @V(x)\n    else -> 0\n}\nprintln("v {n}")', False),
    'type_match': ('interface', '', 'match @P {\n    Square(x) -> println("v {x.size()}")\n    Round(r) -> println("round {r.n}")\n}', True),
    'is': ('interface', '', 'if @P is Square { println("v @N") }', False),
    'iface_method': ('interface', '', 'println("v {@P.size()}")', True),
    'null_test': ('optional', '', 'if @P != null { println("v @N") }', False),
    'null_test_eq': ('optional', '', 'if @P == null { println("none") } else { println("v @N") }', False),
    'method': ('object', '', 'println("v {@P.size()}")', True),
    'field': ('object', '', 'println("v {@P.ss[1].len() + @P.n + @NAME}")', True),
    'for_field': ('object', '', 'var k = 0\nfor s in @P.ss { k += s.len() }\nprintln("v {k - @NAME + @REST}")', False),
    'for': ('row', '', 'var k = 0\nfor t in @P { k += t.size() }\nprintln("v {k - @N}")', False),
    'for_index': ('row', '', 'println("v {@P[1].size()}")', True),
    'binding': ('copy', '', 'val x = @P\nprintln("v {@V(x)}")', False),
    'tuple': ('copy', '', 'val (x, k) = (@P, 0)\nprintln("v {@V(x) + k}")', False),
    'statement': ('each', '', '@P\nprintln("v @N")', False),
    # Evaluated ahead of a `try` to its right (#2819).
    'argument_try': ('any', 'func use(x: T, k: Int) -> Int { return @V(x) + k }\n', 'println("v {use(@P, try number(0))}")', True),
    'method_try': ('object', 'func same(x: Int, k: Int) -> Int { return x + k }\n', 'println("v {same(@P.size(), try number(0))}")', True),
    'null_test_try': ('optional', '', 'if (@P != null) == (try number(1) == 1) { println("v @N") }', False),
    'argument': ('any', 'func use(x: T) -> Int { return @V(x) }\n', 'println("v {use(@P)}")', True),
}

# The pattern of the part's variant and how the arm reads the value.
PATTERNS = {
    'enum_string': ('Shape.Sq(i, s)', lambda x: 'i + s.len()'),
    'enum_object': ('Slot.Full(x)', lambda x: 'x.size()'),
    'enum_list': ('Rows.Some(x)', lambda x: 'x[0].len() + x.get(1).len()'),
    'enum_nocopy': ('Hold.Got(x)', lambda x: 'x.n + x.label.len()'),
}

# How a binding, a tuple or an argument reads the value from x.
VALUE = {
    'enum_string': None, 'enum_object': None, 'enum_list': None, 'enum_nocopy': None,
    'interface': lambda x: '%s.size()' % x,
    'interface_nocopy': lambda x: '%s.size()' % x,
    'optional': None,
    'object': lambda x: '%s.size()' % x,
    'object_nocopy': lambda x: '%s.size()' % x,
    'row': lambda x: '%s[1].size()' % x,
}

COPYABLE = {'enum_string', 'enum_object', 'enum_list', 'interface', 'object', 'row'}


def takes(kind, consumer):
    cls = CONSUMERS[consumer][0]
    kcls = KINDS[kind][4]
    if cls == 'each':
        return True
    if cls == 'any':
        return VALUE[kind] is not None
    if cls == 'copy':
        # A list, an interface value or a value holding one is moved or
        # lent, never copied implicitly (E0328); a nocopy part is E0286.
        return kind in ('enum_string', 'object') and VALUE.get(kind) is not None
    return cls == kcls


# `get` of a list that is a temporary: the list is released as soon as
# `get` returns, before the statement, the arm or the loop has used the
# element (#2550, pull request #2908).
GET_WAYS = ('literal_get', 'call_get', 'call_list_get', 'construct_list_get', 'shared_list_get')
NOCOPY_KINDS = ('enum_nocopy', 'interface_nocopy', 'object_nocopy')


def held(kind, way, consumer):
    """(issue, how the program ends) for a cell an open issue holds."""
    if consumer == 'statement' and way in GET_WAYS:
        return None     # the element is lent, and nothing reads it
    if way.startswith(MATCH_WAYS):
        # An interface value that is an element of a view of an array is
        # copied for the match, also when the view has a name.
        if kind == 'interface_nocopy' and way == 'view_of_fixed_index':
            return ('#3172', ('drops',))
        return None
    if way in GET_WAYS:
        if kind in ('enum_string', 'enum_object', 'enum_list'):
            return ('#2550', ('invalid',))
        if kind in ('object', 'object_nocopy', 'row') and way in ('literal_get', 'call_get'):
            return ('#2550', ('invalid',))
        if consumer in ('for_field', 'for'):
            return ('#2550', ('invalid',))
        # A `match` on a value that holds a `nocopy` object keeps the
        # temporary the list is in (#2819).
        return None
    # A `match` keeps the temporary its subject is a part of, and a part of
    # a temporary object that is tested, read or is a statement is used where
    # it lies (#2819), as a part of the object behind a `shared` handle an
    # expression made is (#2579). What is left: an element of a list that is
    # itself the temporary, read by anything but a `match`, is copied out of
    # the list, and the copy and the list both drop the object (#2550). A
    # part only tested with `is` keeps the copy undropped instead (a leak).
    if kind not in NOCOPY_KINDS or way not in ('literal_index', 'call_index'):
        return None
    if consumer in ('match', 'match_value', 'type_match'):
        return None
    return ('#2550', ('leak',) if consumer == 'is' else ('drops',))


def program(kind, way, consumer):
    kdecls, typ, new, value, cls, nocopy = KINDS[kind]
    wdecls, part, parts, before = WAYS[way]
    _, top, body, printed_first = CONSUMERS[consumer]
    n = value(1)
    if consumer in ('match', 'match_value'):
        pat, read = PATTERNS[kind]
        body = body.replace('@PAT', pat).replace('@V(x)', read('x'))
    elif consumer == 'for':
        # The row is part 1: two objects made from 1; the line reads the
        # sum less one of them.
        body = body.replace('@N', '%d' % value(1))
    elif consumer == 'field':
        body = body.replace('@NAME', '%d' % (value(1) - NAME_LEN - 1))
    elif consumer == 'for_field':
        # ss holds name(1) and name(2).
        body = body.replace('@NAME', '%d' % (2 * NAME_LEN)).replace('@REST', '%d' % value(1))
    vf = VALUE.get(kind)
    if vf:
        body = body.replace('@V(x)', vf('x'))
        top = top.replace('@V(x)', vf('x'))
    body = body.replace('@N', '%d' % n).replace('@P', part)
    src = PRELUDE + kdecls + wdecls + top
    src = re.sub(r'\bT\b', lambda m: typ, src)
    src = src.replace('NEW0', new(0)).replace('NEW1', new(1))
    body = body.replace('NEW0', new(0)).replace('NEW1', new(1))
    # A statement with a `try` is in a function that can return its error.
    tries = 'try ' in body
    if tries:
        src += 'func number(k: Int) -> Result[Int, String] { return Result.Ok(k) }\n'
        src += 'func run() -> Result[Int, String] {\n    println("before")\n'
    else:
        src += 'func main() {\n    println("before")\n'
    lines = ([before] if before else []) + body.split('\n')
    src += ''.join('    %s\n' % line for line in lines)
    if tries:
        src += '    return Result.Ok(0)\n}\nfunc main() {\n    val ran = run()\n'
    src += '    println("end")\n}\n'
    # Each time the statement names the part it makes a temporary; a local
    # is made once, and dropped when main ends.
    made = 1 if way.startswith('local') else len(re.findall(r'@P(?!AT)', CONSUMERS[consumer][2]))
    drops = 0 if way.startswith('heap_') else nocopy * parts * made
    # A temporary that is read whole (a receiver, an argument) may end as
    # soon as the expression that used it is done, before the statement
    # prints (manual 6.1); a match subject lasts for the match.
    if way == 'made' and consumer not in ('match', 'type_match'):
        printed_first = False
    return src, n, drops, printed_first


def matrix():
    cells = []
    for kind in KINDS:
        for way in WAYS:
            for consumer in CONSUMERS:
                if not takes(kind, consumer):
                    continue
                if way.startswith(MATCH_WAYS) and 'match' not in consumer:
                    continue
                # A list of interface values has no view (E0220).
                if kind.startswith('interface') and 'view' in way and way != 'view_of_fixed_index':
                    continue
                # A line that starts with `[` or `(` goes on with the
                # expression of the line before it.
                if consumer == 'statement' and way.startswith(('literal', 'shared')):
                    continue
                # A part of a binding to the left of a `try` is refused at
                # build time (E0347): the tried expression may change it.
                if consumer.endswith('_try') and way == 'local_index':
                    continue
                # So is one that cannot be copied behind a `shared` handle
                # (#2579).
                if (consumer == 'argument_try' and kind in NOCOPY_KINDS and
                        way in ('shared_field', 'shared_list_index')):
                    continue
                cells.append(('%s-%s-%s' % (kind, way, consumer), kind, way, consumer))
    return cells


def run(cmd, cwd, timeout=600):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, d, kind, way, consumer, valgrind, modes):
    src, expect, drops, before = program(kind, way, consumer)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'check', 'p.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc)
    for mode in modes:
        exe = 'p_' + mode
        flags = ['--release'] if mode == 'release' else []
        rc, o, e = run([ironc, 'build'] + flags + ['p.iron', '-o', exe], d)
        if rc != 0:
            return 'no-build (%s): %s' % (mode, (o + e).strip()[-300:])
        rc, o, e = run([valgrind, '-q', '--error-exitcode=9', '--leak-check=full',
                        '--errors-for-leak-kinds=%s' % ('none' if way.startswith('heap_') else 'definite'),
                        './' + exe], d)
        if 'Invalid read' in e or 'Invalid write' in e or 'Invalid free' in e:
            return 'invalid (%s)' % mode
        heap = way.startswith('heap_')
        if 'definitely lost' in e and not heap:
            return 'leak (%s)' % mode
        if rc != 0:
            return 'rc=%d (%s): %s' % (rc, mode, (o + e).strip()[-200:])
        lines = o.split('\n')[:-1]
        if heap:
            if lines.count('made') != 1:
                return 'output (%s): made %d times' % (mode, lines.count('made'))
            lines.remove('made')
        if way.startswith('local'):
            # The local is dropped when main ends, after the last line: its
            # drops are counted as if they came before it.
            tail = []
            while lines and lines[-1].startswith('drop '):
                tail.insert(0, lines.pop())
            lines = lines[:-1] + tail + lines[-1:] if lines else lines
        value = 'v %d' % expect
        if not lines or lines[0] != 'before' or lines[-1] != 'end' or lines.count(value) != 1:
            return 'output (%s): %r' % (mode, o[-200:])
        dropped = [l for l in lines if l.startswith('drop ')]
        if len(dropped) != drops:
            return 'drops (%s): %d of %d' % (mode, len(dropped), drops)
        if len(lines) != 3 + drops:
            return 'output (%s): %r' % (mode, o[-200:])
        if drops and before and lines[1] != value:
            return 'drops (%s): before the value is read' % mode
    return 'clean'


def one(args):
    ironc, work, name, kind, way, consumer, valgrind, modes = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    end = outcome(ironc, d, kind, way, consumer, valgrind, modes)
    problems = []
    issue = held(kind, way, consumer)
    if issue:
        if not end.startswith(issue[1]):
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end))
        end = 'held by %s: %s' % (issue[0], end[:40])
    elif end != 'clean' and not end.startswith('rejected'):
        problems.append('ends %s' % end)
    if not problems:
        shutil.rmtree(d, ignore_errors=True)
    return name, problems, end


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, None, 1
    listing = expect_open = verdicts = False
    modes = ['default', 'release']
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--only':
            only = argv[i + 1]; i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-open':
            expect_open = True
        elif a == '--verdicts':
            verdicts = True
        elif a == '--release-only':
            modes = ['release']
        elif a == '--default-only':
            modes = ['default']
        else:
            pos.append(a)
        i += 1
    cells = matrix()
    if only:
        cells = [c for c in cells if re.search(only, c[0])]
    cells = cells[::stride]
    if listing:
        for c in cells:
            print(c[0])
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('temporary_subject_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind, modes) for c in cells]))
    bad = 0
    tally = {}
    for name, problems, verdict in results:
        key = verdict.split(':')[0]
        tally[key] = tally.get(key, 0) + 1
        if verdicts:
            print('%-56s %s' % (name, verdict))
        for p in problems:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0
    print('%d programs: %s; %d failed' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(tally.items())), bad))
    if bad and not expect_open:
        return 1
    print('temporary_subject_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
