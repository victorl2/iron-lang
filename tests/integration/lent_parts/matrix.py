#!/usr/bin/env python3
"""What a value lent by value owns is kept for the operation (#2027).

A value that is not copied for a call (an object that owns a list, a map
or a set, holds an interface value or has a `copy` or `drop` block; a set;
an optional list, map or set; an enum or a fixed array of such parts) is lent as the bytes of the caller's place. Code that runs while
the operation uses it may replace the place or change the value where it
is. The generated code keeps every part the value owns for the operation:
counted parts are retained and buffers are pinned.

This writes one program for every combination that makes sense of

  kind    what is lent (KINDS below)
  place   where it is read from: a global, a field of a global object, an
          element of a global list, the variable of a `for` loop over
          that list, a field of an object behind a `shared` handle
  route   who changes the place: the callee itself, a function it calls,
          a function it hands its parameter on to (down a recursion), a
          function value it finds in an object it was given, a later
          operand of the call, a function value among the operands, a
          `readonly` method of the value called on the place
  change  what happens to the place: it is replaced, the list it is an
          element of is replaced or grown, or the value is changed where
          it is (per kind); or, as a near miss, another place is replaced

builds each without the checker and runs it under valgrind. A program

  - never makes a memory error;
  - ends normally, or is stopped by the pin of a list ("list changed
    while a pointer to one of its elements is in use");
  - is stopped ("a part of a value that is in use was released") when an
    object with a `drop` block is replaced while it is lent, and in no
    other combination (#2390);
  - is stopped by the guard of the round ("an element that a for loop is
    reading was released", #2382), before a `drop` block runs, where the
    value is the variable of a `for` loop, has a `drop` block and its
    element or the list is replaced: these programs and no other (where
    the callee guards the same bytes, the stop reads as the one above);
  - is stopped ("a value that is in use was changed", #2876) where an
    element of a list the value owns is assigned to while the operation
    runs, and in no other combination;
  - when it ends normally after a replacement, printed what the callee
    read from the value it was lent, which is what the place held then;
  - runs no `copy` block because of what the callee does, and no `drop`
    block but that of the value that is replaced (beside a later operand
    that runs code, or a function value, the keep of #1522 is the copy of
    a `val` binding, as before);
  - as a near miss ends normally, with the value, and loses no memory;
  - for a value that holds a lock, a channel, an object declared
    `nocopy`, an object with a `drop` block or an interface value in its
    own bytes and is passed through a pointer (the `guarded_copy_*` kinds,
    #2420): when it ends normally, printed what the value held when the
    operand was evaluated, also where the value was changed where it is;
    is stopped ("an object that is in use was changed") where the object
    declared `nocopy` in it is changed by a method or by an assignment to
    a field, and in no other combination; may be stopped by the pin or by
    the guard of the place, and never as a near miss;
  - for a value that holds an interface value with a `nocopy` implementor
    (the `nocopy_impl_*` kinds, #2431): makes no memory error either; is
    stopped ("an object that is in use was changed") where a method
    changes the `nocopy` object in the place while the operation reads its
    copy, and in no other combination; may be stopped by the guard of the
    place where the place, its list or a part is replaced, and never as a
    near miss.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept]

--stride N takes every Nth program (the test suite runs one in seven; the
whole matrix is run by hand when the keep is changed).

--expect-unkept is for a compiler from before the change: memory errors
are counted and not failures (the evidence of what the keep closed).
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'
# The pin of the list an element lent as a copy of its bytes lies in, when
# an object declared `nocopy` in it is recorded there (#2420): the list
# may grow, and is not cleared, replaced or freed.
LENT_PIN = 'list changed while one of its elements is lent by value'
RELEASED = 'a part of a value that is in use was released'


def released_allowed(name):
    """An object with a `drop` block that is replaced while it is lent
    (itself, or the list it is an element of) stops the program (#2390):
    its drop block would run under the reader."""
    return name.startswith('object_drop_block') and (
        name.endswith('-replace') or name.endswith('-list_replace'))


GUARD = 'an element that a for loop is reading was released'
CHANGED = 'an object that is in use was changed'
# An element of a list the lent value owns is written where the value is
# kept (#2876): the operation reads its plain fields as they were, and the
# list is not copied for it.
WRITTEN = 'a value that is in use was changed'


def written_expected(name):
    """The change assigns to an element of a list the value owns."""
    kind, _, _, change = name.split('-')
    if not change.startswith('inplace') or kind not in KINDS:
        return False
    return writes_element(KINDS[kind][0], KINDS[kind][4][int(change[len('inplace'):])])


def writes_element(decls, change):
    """An element of a growable list is assigned to: an array of fixed size
    lies in the bytes of the value, of which the operation has a copy."""
    m = re.match(r'@P@(?:\.\w+)*\.(\w+)\[\d+\] = ', change)
    return m is not None and re.search(rf'var {m.group(1)}: \[[^;\]]*\]', decls) is not None


def nocopy_kind(name):
    """A value that holds an interface value with a `nocopy` implementor
    (#2431)."""
    return name.startswith('nocopy_impl_')


def nocopy_released_allowed(name):
    """Such a value has a part the keep does not answer for, and the bytes
    it was read from are guarded (#2390): a change of the place, of the
    list it is an element of or of the value where it is may stop the
    program before a part is released. Replacing another place never
    does."""
    return (nocopy_kind(name) or name.startswith('guarded_copy_')) and not name.endswith('-other')


def changed_expected(name):
    """A method that changes a `nocopy` object where the caller keeps it,
    while the operation reads a copy of its bytes, stops the program
    (#2391): `renew` on the implementor that holds the token."""
    kind, _, _, change = name.split('-')
    # (#2420: the object declared `nocopy` in the value, by a method, by
    # an assignment to a field of it, and replaced: itself, or with the
    # value that holds it)
    if kind == 'guarded_copy_nocopy':
        return change in ('inplace1', 'inplace2', 'inplace3', 'replace')
    return ((kind in ('nocopy_impl_object_sealed', 'nocopy_impl_object_dropped')
             and change == 'inplace3') or
            (kind == 'nocopy_impl_fixed' and change == 'inplace2'))


def guarded(name):
    """Whether the guard of the round stops this program (#2382)."""
    kind, place, _, change = name.split('-')
    return (kind in ('object_drop_block', 'object_drop_block_list') and place == 'for'
            and change in ('replace', 'list_replace'))

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape {
    readonly func area() -> Int
}
object Circle impl Shape {
    val t: String
    val marks: [Int]
    readonly func area() -> Int { return self.t.upper().len() + self.marks[0] }
}
object Dot impl Shape {
    val n: Int
    readonly func area() -> Int { return self.n }
}
var copies = 0
var drops = 0
'''

# kind: (declarations with @METHOD@ where a readonly method may go, type,
#        body of `func mk(i: Int) -> T`, expression over `p` that reads what
#        the value owns, changes of the value where it is over `@P@`)
KINDS = {
    'object_list': ('''object Crate {
    var items: [String]
    var tag: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.tag = name(i + 2)
    }
@METHOD@}
''', 'Crate', 'return Crate(i)', 'p.items[0].upper().len() + p.tag.upper().len() + p.items.len()',
                    ['@P@.tag = name(9)', '@P@.items[0] = name(9)', '@P@.items = [name(9)]',
                     'for i in range(40) { @P@.items.push(name(i)) }', '@P@.items.clear()']),
    'object_map': ('''object Book {
    var pages: Map[String, String]
    var tag: String
    init(i: Int) {
        self.pages = Map[String, String]()
        self.pages.put("k", name(i))
        self.tag = name(i + 1)
    }
@METHOD@}
''', 'Book', 'return Book(i)', 'p.pages.get_or("k", "none").upper().len() + p.tag.upper().len()',
                   ['@P@.tag = name(9)', '@P@.pages.put("k", name(9))',
                    'for i in range(40) { @P@.pages.put(name(i), name(i)) }',
                    '@P@.pages = Map[String, String]()']),
    'object_set': ('''object Seen {
    var ids: Set[String]
    var tag: String
    init(i: Int) {
        self.ids = Set[String]()
        self.ids.add(name(i))
        self.tag = name(i + 1)
    }
@METHOD@}
''', 'Seen', 'return Seen(i)', 'p.ids.len() + p.tag.upper().len()',
                   ['@P@.tag = name(9)', 'for i in range(40) { @P@.ids.add(name(i)) }',
                    '@P@.ids = Set[String]()']),
    'object_interface': ('''object Frame {
    var s: Shape
    var tag: String
    init(i: Int) {
        self.s = Circle(name(i), [i, i + 1])
        self.tag = name(i + 1)
    }
@METHOD@}
''', 'Frame', 'return Frame(i)', 'p.s.area() + p.tag.upper().len()',
                         ['@P@.tag = name(9)', '@P@.s = Dot(3)', '@P@.s = Circle(name(9), [9])']),
    'object_copy_block': ('''object Tok {
    var a: String
    init(i: Int) { self.a = name(i) }
    copy { copies += 1 }
@METHOD@}
''', 'Tok', 'return Tok(i)', 'p.a.upper().len()', ['@P@.a = name(9)']),
    'object_drop_block': ('''object Res {
    var a: String
    init(i: Int) { self.a = name(i) }
    drop { drops += 1 }
@METHOD@}
''', 'Res', 'return Res(i)', 'p.a.upper().len()', ['@P@.a = name(9)']),
    'object_drop_block_list': ('''object Pond {
    var items: [String]
    init(i: Int) { self.items = [name(i), name(i + 1)] }
    drop { drops += 1 }
@METHOD@}
''', 'Pond', 'return Pond(i)', 'p.items[1].upper().len()', ['@P@.items[1] = name(9)']),
    'object_nested': ('''object Inner {
    var items: [String]
    init(i: Int) { self.items = [name(i)] }
}
object Outer {
    var inner: Inner
    var more: [String]?
    var tag: String
    init(i: Int) {
        self.inner = Inner(i)
        self.more = [name(i + 1)]
        self.tag = name(i + 2)
    }
@METHOD@}
func more_len(m: [String]?) -> Int {
    if m != null { return m[0].upper().len() }
    return 0
}
''', 'Outer', 'return Outer(i)',
                      'p.inner.items[0].upper().len() + more_len(p.more) + p.tag.upper().len()',
                      ['@P@.tag = name(9)', '@P@.inner = Inner(9)', '@P@.more = null',
                       '@P@.inner.items[0] = name(9)']),
    'object_generic': ('''object Stack[T] {
    var items: [T]
    var tag: String
    init(first: T, tag: String) {
        self.items = [first]
        self.tag = tag
    }
}
''', 'Stack[String]', 'return Stack[String](name(i), name(i + 1))',
                       'p.items[0].upper().len() + p.tag.upper().len()',
                       ['@P@.tag = name(9)', '@P@.items = [name(9)]']),
    'optional_object': ('''object Crate {
    var items: [String]
    var tag: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.tag = name(i + 2)
    }
}
func crate_len(c: Crate?) -> Int {
    if c != null { return c.items[0].upper().len() + c.tag.upper().len() }
    return 0
}
''', 'Crate?', 'return Crate(i)', 'crate_len(p)', ['@P@ = null']),
    'optional_list': ('''func list_len(m: [String]?) -> Int {
    if m != null { return m[0].upper().len() + m.len() }
    return 0
}
''', '[String]?', 'return [name(i), name(i + 1)]', 'list_len(p)', ['@P@ = null']),
    'optional_map': ('''func map_len(m: Map[String, String]?) -> Int {
    if m != null { return m.get_or("k", "none").upper().len() }
    return 0
}
''', 'Map[String, String]?', '''var m = Map[String, String]()
    m.put("k", name(i))
    return m.take()''', 'map_len(p)', ['@P@ = null']),
    'set': ('', 'Set[String]', '''var s = Set[String]()
    s.add(name(i))
    s.add(name(i + 1))
    return s.take()''', 'p.len()', ['for i in range(40) { @P@.add(name(i)) }']),
    'optional_set': ('''func set_len(s: Set[String]?) -> Int {
    if s != null { return s.len() }
    return 0
}
''', 'Set[String]?', '''var s = Set[String]()
    s.add(name(i))
    return s.take()''', 'set_len(p)', ['@P@ = null']),
    'enum_interface': ('''enum Held { One(Shape), Text(String) }
func held_len(e: Held) -> Int {
    match e {
        Held.One(s) -> { return s.area() }
        Held.Text(s) -> { return s.upper().len() }
    }
    return 0
}
''', 'Held', 'return Held.One(Circle(name(i), [i]))', 'held_len(p)', ['@P@ = Held.Text(name(9))']),
    'enum_list': ('''enum Bag { Many([String]), One(String) }
func bag_len(b: Bag) -> Int {
    match b {
        Bag.Many(ys) -> { return ys[0].upper().len() + ys.len() }
        Bag.One(s) -> { return s.upper().len() }
    }
    return 0
}
''', 'Bag', 'return Bag.Many([name(i), name(i + 1)])', 'bag_len(p)', ['@P@ = Bag.One(name(9))']),
    'fixed_interface': ('', '[Shape; 2]',
                        'return [Circle(name(i), [i]), Circle(name(i + 1), [i + 1])]',
                        'p[0].area() + p[1].area()', ['@P@[0] = Dot(3)']),
    'fixed_lists': ('', '[[String]; 2]', 'return [[name(i)], [name(i + 1)]]',
                    'p[0][0].upper().len() + p[1].len()', ['@P@[0] = [name(9)]']),
}

# A value whose only part that is never copied is an interface value with
# an implementor that is or holds a `nocopy` object (#2431). It is given as
# its bytes like any value that holds an interface value, and before the
# change nothing kept what it owns. `Sealed` holds the `nocopy` object,
# `Loose` owns a String and a list and may be copied, `Wide` is kept behind
# a pointer. Every implementor is built somewhere in each program, so the
# generated code counts all of them.
def nocopy_decls(drop):
    return '''nocopy object Token {
    var label: String
    init(i: Int) { self.label = name(i) }
    func rename(i: Int) { self.label = name(i) }
''' + ('    drop { drops += 1 }\n' if drop else '') + '''}
interface Part {
    readonly func weight() -> Int
    func renew(i: Int)
}
object Sealed impl Part {
    var tok: Token
    var n: Int
    init(i: Int) {
        self.tok = Token(i)
        self.n = i
    }
    readonly func weight() -> Int { return self.tok.label.upper().len() + self.n }
    func renew(i: Int) { self.tok.rename(i) }
}
object Loose impl Part {
    var t: String
    var marks: [Int]
    init(i: Int) {
        self.t = name(i)
        self.marks = [i, i + 1]
    }
    readonly func weight() -> Int { return self.t.upper().len() + self.marks[0] }
    func renew(i: Int) { self.t = name(i) }
}
object Wide impl Part {
    var t: String
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    var i: Int
    var j: Int
    var k: Int
    init(n: Int) {
        self.t = name(n)
        self.a = n
        self.b = n
        self.c = n
        self.d = n
        self.e = n
        self.f = n
        self.g = n
        self.h = n
        self.i = n
        self.j = n
        self.k = n
    }
    readonly func weight() -> Int { return self.t.upper().len() + self.a + self.k }
    func renew(i: Int) { self.t = name(i) }
}
func part(k: Int, i: Int) -> Part {
    if k == 0 { return Sealed(i) }
    if k == 1 { return Loose(i) }
    return Wide(i)
}
var parts_built = part(0, 0).weight() + part(1, 0).weight() + part(2, 0).weight()
'''


def nocopy_frame(k):
    return '''object Frame2 {
    var s: Part
    var tag: String
    init(i: Int) {
        self.s = part(''' + str(k) + ''', i)
        self.tag = name(i + 1)
    }
@METHOD@}
'''


FRAME2_CHANGES = ['@P@.tag = name(9)', '@P@.s = part(1, 9)', '@P@.s = part(0, 9)', '@P@.s.renew(9)',
                  '@P@.s = part(2, 9)']
# (Kept apart from KINDS: stage_keep/matrix.py takes that table for its own
# programs, and has kinds of its own for this, #2623.)
NOCOPY_KINDS = {}
NOCOPY_KINDS.update({
    'nocopy_impl_object_loose': (nocopy_decls(False) + nocopy_frame(1), 'Frame2', 'return Frame2(i)',
                                 'p.s.weight() + p.tag.upper().len()', FRAME2_CHANGES),
    'nocopy_impl_object_sealed': (nocopy_decls(False) + nocopy_frame(0), 'Frame2', 'return Frame2(i)',
                                  'p.s.weight() + p.tag.upper().len()', FRAME2_CHANGES),
    'nocopy_impl_object_wide': (nocopy_decls(False) + nocopy_frame(2), 'Frame2', 'return Frame2(i)',
                                'p.s.weight() + p.tag.upper().len()', FRAME2_CHANGES),
    'nocopy_impl_object_dropped': (nocopy_decls(True) + nocopy_frame(0), 'Frame2', 'return Frame2(i)',
                                   'p.s.weight() + p.tag.upper().len()', FRAME2_CHANGES),
    'nocopy_impl_nested': (nocopy_decls(False) + nocopy_frame(1).replace('@METHOD@', '') + '''object Outer2 {
    var inner: Frame2
    var other: Part?
    init(i: Int) {
        self.inner = Frame2(i)
        self.other = part(0, i)
    }
@METHOD@}
func other_weight(o: Part?) -> Int {
    if o != null { return o.weight() }
    return 0
}
''', 'Outer2', 'return Outer2(i)', 'p.inner.s.weight() + other_weight(p.other)',
                           ['@P@.inner = Frame2(9)', '@P@.inner.s = part(0, 9)', '@P@.other = null',
                            '@P@.inner.s.renew(9)', '@P@.other = part(1, 9)']),
    'nocopy_impl_optional': (nocopy_decls(False) + nocopy_frame(1).replace('@METHOD@', '') + '''func frame_weight(c: Frame2?) -> Int {
    if c != null { return c.s.weight() + c.tag.upper().len() }
    return 0
}
''', 'Frame2?', 'return Frame2(i)', 'frame_weight(p)', ['@P@ = null']),
    'nocopy_impl_enum_loose': (nocopy_decls(False) + '''enum Held2 { One(Part), Text(String) }
func held2_weight(e: Held2) -> Int {
    match e {
        Held2.One(s) -> { return s.weight() }
        Held2.Text(s) -> { return s.upper().len() }
    }
    return 0
}
''', 'Held2', 'return Held2.One(part(1, i))', 'held2_weight(p)', ['@P@ = Held2.Text(name(9))']),
    'nocopy_impl_enum_dropped': (nocopy_decls(True) + '''enum Held2 { One(Part), Text(String) }
func held2_weight(e: Held2) -> Int {
    match e {
        Held2.One(s) -> { return s.weight() }
        Held2.Text(s) -> { return s.upper().len() }
    }
    return 0
}
''', 'Held2', 'return Held2.One(part(0, i))', 'held2_weight(p)', ['@P@ = Held2.Text(name(9))']),
    'nocopy_impl_enum_object': (nocopy_decls(False) + nocopy_frame(2).replace('@METHOD@', '') + '''enum Slot2 { Full(Frame2), Empty }
func slot2_weight(e: Slot2) -> Int {
    match e {
        Slot2.Full(f) -> { return f.s.weight() + f.tag.upper().len() }
        Slot2.Empty -> { return 0 }
    }
    return 0
}
''', 'Slot2', 'return Slot2.Full(Frame2(i))', 'slot2_weight(p)', ['@P@ = Slot2.Empty']),
    'nocopy_impl_fixed': (nocopy_decls(False), '[Part; 2]', 'return [part(1, i), part(0, i + 1)]',
                          'p[0].weight() + p[1].weight()',
                          ['@P@[0] = part(1, 3)', '@P@[1] = part(0, 3)', '@P@[1].renew(9)',
                           '@P@[0].renew(9)']),
})

# A value that holds, in its own bytes, a part the keep neither retains
# nor pins (a lock, an object declared `nocopy`, an object with a `drop`
# block, an interface value) and that a parameter therefore borrows through
# a pointer (#2420): it is lent as the bytes it had at the call, under the
# guard of the bytes it was read from. Every program of these kinds that
# ends normally is checked for the value the callee read, a change of the
# value where it is included: the callee reads the value as it was.
GUARDED_COPY_DECLS = '''nocopy object Tok {
    var n: Int
    var s: String
    init(i: Int) {
        self.n = i
        self.s = name(i)
    }
    func renew(i: Int) { self.n = i }
}
object Res2 {
    var n: Int
    init(i: Int) { self.n = i }
    drop { drops = drops + 1 }
}
'''
GUARDED_COPY_KINDS = {
    'guarded_copy_lock': (GUARDED_COPY_DECLS + '''object WithLock {
    var n: Int
    var tag: String
    val m: Mutex[Int]
    init(i: Int) {
        self.n = i
        self.tag = name(i)
        self.m = Mutex[Int](i)
    }
@METHOD@}
''', 'WithLock', 'return WithLock(i)', 'p.n + p.tag.upper().len()',
                          ['@P@.n = 9', '@P@.tag = name(9)']),
    'guarded_copy_channel': (GUARDED_COPY_DECLS + '''object WithChannel {
    var n: Int
    var marks: [Int]
    val ch: Channel[Int]
    init(i: Int) {
        self.n = i
        self.marks = [i, i]
        self.ch = Channel[Int](2)
    }
@METHOD@}
''', 'WithChannel', 'return WithChannel(i)', 'p.n + p.marks[1]',
                             ['@P@.n = 9', '@P@.marks = [9, 9, 9]']),
    'guarded_copy_nocopy': (GUARDED_COPY_DECLS + '''object WithTok {
    var n: Int
    var t: Tok
    init(i: Int) {
        self.n = i
        self.t = Tok(i)
    }
@METHOD@}
''', 'WithTok', 'return WithTok(i)', 'p.n + p.t.n + p.t.s.upper().len()',
                            ['@P@.n = 9', '@P@.t.renew(9)', '@P@.t.n = 9', '@P@.t = Tok(9)']),
    'guarded_copy_drop_box': (GUARDED_COPY_DECLS + '''object WithRes {
    var n: Int
    var r: Res2
    var b: Box[Int]
    init(i: Int) {
        self.n = i
        self.r = Res2(i)
        self.b = Box[Int](i)
    }
@METHOD@}
''', 'WithRes', 'return WithRes(i)', 'p.n + p.r.n',
                              ['@P@.n = 9', '@P@.r = Res2(9)']),
    'guarded_copy_interface_box': (GUARDED_COPY_DECLS + '''object WithShape {
    var n: Int
    var sh: Shape
    var b: Box[Int]
    init(i: Int) {
        self.n = i
        self.sh = Circle(name(i), [i, i])
        self.b = Box[Int](i)
    }
@METHOD@}
''', 'WithShape', 'return WithShape(i)', 'p.n + p.sh.area()',
                                   ['@P@.n = 9', '@P@.sh = Dot(4)']),
    'guarded_copy_fixed': (GUARDED_COPY_DECLS + '''object WithLock {
    var n: Int
    val m: Mutex[Int]
    init(i: Int) {
        self.n = i
        self.m = Mutex[Int](i)
    }
}
''', '[WithLock; 2]', 'return [WithLock(i), WithLock(i + 1)]', 'p[0].n + p[1].n',
                           ['@P@[0].n = 9', '@P@[1].n = 9']),
}

PLACES = ['global', 'field', 'element', 'for', 'handle']
ROUTES = ['callee', 'inner', 'forward', 'carried', 'later', 'function', 'method']


def program(kind, place, route, change):
    """The text of one program, or None when the combination is not one."""
    decls, typ, mk, read, inplace = (KINDS.get(kind) or NOCOPY_KINDS.get(kind) or
                                     GUARDED_COPY_KINDS[kind])
    if route == 'method' and '@METHOD@' not in decls:
        return None
    if place == 'for' and route == 'method':
        return None
    operand = {'global': 'g', 'field': 'h.v', 'element': 'xs[0]', 'for': 'x', 'handle': 'k.v'}[place]
    target = {'global': 'g', 'field': 'h.v', 'element': 'xs[0]', 'for': 'xs[0]', 'handle': 'k.v'}[place]
    if change == 'replace':
        chg = f'{target} = mk(5)'
    elif change == 'other':
        chg = 'spare = mk(5)'
    elif change == 'list_replace':
        if place not in ('element', 'for'):
            return None
        chg = 'xs = [mk(5)]'
    elif change == 'list_grow':
        if place not in ('element', 'for'):
            return None
        chg = 'for i in range(40) { xs.push(mk(i)) }'
    else:
        n = int(change[len('inplace'):])
        if n >= len(inplace):
            return None
        chg = inplace[n].replace('@P@', target)
    method = ''
    if route == 'method':
        method = f'''    readonly func first() -> Int {{
        {chg}
        val p = self
        return {read}
    }}
'''.replace('val p = self\n        return ' + read,
            'return ' + read.replace('p.', 'self.').replace('(p)', '(self)'))
    out = [PRELUDE, decls.replace('@METHOD@', method)]
    out.append(f'func mk(i: Int) -> {typ} {{\n    {mk}\n}}\n')
    out.append(f'func rd(p: {typ}) -> Int {{ return {read} }}\n')
    out.append(f'var spare: {typ} = mk(7)\n')
    if place == 'global':
        out.append(f'var g: {typ} = mk(1)\n')
    elif place in ('field', 'handle'):
        out.append(f'object Holder {{\n    var v: {typ}\n    init() {{ self.v = mk(1) }}\n}}\n')
        out.append('var h = Holder()\n' if place == 'field' else 'var k = shared Holder()\n')
    else:
        out.append(f'var xs: [{typ}] = []\n')
    out.append('object Bx { val f: func() -> Void }\n')
    out.append(f'func chg() {{\n    {chg}\n}}\n')
    out.append('func chg_n() -> Int {\n    chg()\n    return 0\n}\n')
    if route == 'callee':
        out.append(f'func cl(p: {typ}) -> Int {{\n    {chg}\n    return {read}\n}}\n')
        call = f'cl({operand})'
    elif route == 'inner':
        out.append(f'func cl(p: {typ}) -> Int {{\n    chg()\n    return {read}\n}}\n')
        call = f'cl({operand})'
    elif route == 'forward':
        # The callee hands its parameter on, and the function it hands it
        # to changes the place: the first caller's keep lasts for both.
        out.append(f'func deep(p: {typ}, n: Int) -> Int {{\n    if n > 0 {{ return deep(p, n - 1) }}\n'
                   f'    {chg}\n    return {read}\n}}\n')
        out.append(f'func cl(p: {typ}) -> Int {{ return deep(p, 2) }}\n')
        call = f'cl({operand})'
    elif route == 'carried':
        out.append(f'func cl(p: {typ}, b: Bx) -> Int {{\n    b.f()\n    return {read}\n}}\n')
        call = f'cl({operand}, Bx(func() {{ chg() }}))'
    elif route == 'later':
        out.append(f'func cl(p: {typ}, n: Int) -> Int {{ return {read} + n }}\n')
        call = f'cl({operand}, chg_n())'
    elif route == 'function':
        out.append(f'func cl(p: {typ}, f: func() -> Void) -> Int {{\n    f()\n    return {read}\n}}\n')
        call = f'cl({operand}, func() {{ chg() }})'
    else:
        call = f'{operand}.first()'
    main = ['func main() {', '    val want = rd(mk(1))']
    if place in ('element', 'for'):
        main.append('    xs.push(mk(1))')
    main.append('    val copied = copies')
    main.append('    val dropped = drops')
    if place == 'for':
        main += ['    var got = 0', '    for x in xs {', f'        got = {call}', '        break', '    }']
    else:
        main.append(f'    val got = {call}')
    # Beside a later operand that runs code or a function value the
    # operand is kept by the copy of a `val` binding (#1522), which runs
    # the block; a call alone runs none.
    if route in ('callee', 'inner', 'forward', 'method'):
        main.append('    if copies != copied { println("a copy block ran") }')
        main.append('    if drops > dropped + 1 { println("a drop block ran for the call") }')
    if change.startswith('inplace') and not kind.startswith('guarded_copy_'):
        main.append('    println("done")')
    else:
        main.append('    if got == want { println("ok") } else { println("WRONG {got} {want}") }')
    main.append('}')
    return ''.join(out) + '\n'.join(main) + '\n'


def cases():
    changes = ['replace', 'other', 'list_replace', 'list_grow'] + [f'inplace{n}' for n in range(5)]
    for kind in list(KINDS) + list(NOCOPY_KINDS) + list(GUARDED_COPY_KINDS):
        for place in PLACES:
            for route in ROUTES:
                for change in changes:
                    text = program(kind, place, route, change)
                    if text is not None:
                        yield f'{kind}-{place}-{route}-{change}', text


def run_one(ironc, work, name, text, valgrind):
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
    cmd = [exe]
    near = name.endswith('-other')
    if valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=77']
        if near:
            cmd += ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect']
        cmd.append(exe)
    try:
        r = subprocess.run(cmd, cwd=work, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'run-timeout', ''
    memory = any(line.startswith('==') for line in r.stderr.splitlines())
    if memory:
        return name, 'memory', r.stderr[-3000:]
    if r.returncode in (134, -6) and CHANGED in r.stderr:
        return name, 'changed' if changed_expected(name) else 'changed-wrongly', r.stderr[-500:]
    if changed_expected(name) and r.returncode == 0:
        return name, 'unchanged', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
    if r.returncode in (134, -6) and WRITTEN in r.stderr:
        return name, 'written' if written_expected(name) else 'written-wrongly', r.stderr[-500:]
    if written_expected(name) and r.returncode == 0:
        return name, 'unwritten', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
    if r.returncode in (134, -6) and GUARD in r.stderr:
        return name, 'guarded' if guarded(name) else 'failed', r.stderr[-500:]
    if r.returncode in (134, -6) and RELEASED in r.stderr and guarded(name):
        # the callee was lent the variable and guards the same bytes
        # (#2390): the stop names the operation that is running
        return name, 'guarded', r.stderr[-500:]
    if guarded(name):
        return name, 'unguarded', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
    if r.returncode in (134, -6) and (PIN in r.stderr or LENT_PIN in r.stderr):
        return name, 'near-miss-stopped' if near else 'stopped', r.stderr[-500:]
    if r.returncode in (134, -6) and RELEASED in r.stderr:
        return name, ('released' if released_allowed(name) or nocopy_released_allowed(name)
                      else 'released-wrongly'), r.stderr[-500:]
    if r.returncode != 0:
        return name, 'failed', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
    last = r.stdout.strip().splitlines()[-1:] or ['']
    if 'a copy block ran' in r.stdout or 'a drop block ran' in r.stdout:
        return name, 'block', r.stdout[-500:]
    if last[0] not in ('ok', 'done'):
        return name, 'wrong', r.stdout[-500:]
    return name, 'clean', ''


def main():
    args = sys.argv[1:]
    jobs, only, expect_unkept, listing, stride = 4, None, False, False, 1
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
        else:
            pos.append(args[i]); i += 1
    todo = [(n, t) for n, t in cases() if only is None or only in n][::stride]
    if listing:
        for n, _ in todo:
            print(n)
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    valgrind = subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode == 0
    if not valgrind:
        print('lent_parts_matrix SKIPPED (no valgrind)')
        return 0
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: run_one(ironc, work, c[0], c[1], valgrind), todo))
    counts = {}
    bad = 0
    for name, verdict, detail in results:
        counts[verdict] = counts.get(verdict, 0) + 1
        ok = (verdict in ('clean', 'stopped', 'released', 'guarded', 'changed', 'written') or
              (expect_unkept and verdict in ('memory', 'unguarded', 'unchanged')))
        if not ok:
            bad += 1
            print(f'FAIL {name}: {verdict}\n{detail}')
        elif expect_unkept and verdict == 'memory':
            print(f'unkept {name}')
    summary = ', '.join(f'{v} {k}' for k, v in sorted(counts.items()))
    if bad:
        print(f'lent_parts_matrix FAILED ({len(results)} programs: {summary})')
        return 1
    print(f'lent_parts_matrix OK ({len(results)} programs: {summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
