#!/usr/bin/env python3
"""Differential fuzzer for the move of a kept copy (#2034, src/lir/keep_move.c,
docs/dev/KEEP-MOVE.md).

A callee that keeps its argument copies it (`self.rows.push(r.copy())`).
Where the caller was about to drop the argument, an optimized build calls
an owning form of the callee in which the copy hands the value over. That
is an optimization only: the program must print, return and drop exactly
what it does without it.

Each program here has callees that copy a parameter in many shapes (the
last use, a use after the copy, a copy in a loop, a pointer or a deferred
block that reads the parameter later, ...), or pass it on to another callee
that does (a chain, a function that calls itself, two that call each other) and callers that pass a
temporary, a local at its last use, a local used again, a local a pointer
or a closure reads, a field, an element, the same local twice, ...; over
types the pass may move (lists, objects, optionals of them, enums with
payloads, an enum that holds itself, an instance of a generic object) and types
it must leave alone because a copy or a drop of theirs can be seen (a
`drop` or a `copy` block, a method named `copy`, a `shared` handle to an
object with a `drop` block, an interface value one of whose objects
has a `drop` block). Every kept value is
printed, changed and printed again, so a value two owners share shows.

Each program is built three times, with the pass, with IRON_LIR_SKIP=keepmove
and with --debug, and must print the same and exit the same, also when it
stops with a runtime error (#2315); both builds run under valgrind
(no error, no leak). The pass's report (IRON_KEEP_MOVE_REPORT) is counted,
so a run says how many arguments were handed over, and `--expect-moves`
fails a run in which none was.

    keep_move_fuzz.py IRONC OUTDIR SEED [COUNT] [-j N] [--no-valgrind]
                      [--expect-moves] [--keep]
    keep_move_fuzz.py --print SEED        the program of one seed

Failing programs are kept under OUTDIR/fail/. Exit status 1 when any fails.
"""
import os
import random
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

# ---------------------------------------------------------------- the types
#
# name: the Iron type; decl: declarations it needs; mk: an expression for a
# fresh value made from the Int expression {i}; show / scal: the bodies of
# `show_N(v: T) -> String` and `scal_N(v: T) -> Int`; poke: statements
# that change the value at place {p}; quiet: the pass may move it.

ROW0 = '''object Row {
    var id: Int
    var cells: [Float]
    var name: String
    init(id: Int, cells: [Float], name: String) {
        self.id = id
        self.cells = cells.copy()
        self.name = name
    }
{MARK_Row}}

func row_text(r: Row) -> String {
    var s = "Row({r.id},{r.name},["
    for c in r.cells {
        s = "{s}{c} "
    }
    return "{s}])"
}
'''

MARK = '''    func mark(var hub: Hub) {
        hub.set(self)
    }
'''
# (Row is declared by several types; only `row` hands out its address)
ROW = ROW0.replace('{MARK_Row}', '')
ROW_MARKED = ROW0.replace('{MARK_Row}', MARK)

TYPES = {
    'ints': dict(
        type='[Int]', decl='', quiet=True,
        mk='[{i}, {i} + 1, {i} * 2]',
        show='''    var s = "["
    for x in v {
        s = "{s}{x} "
    }
    return "{s}]"''',
        scal='    return v.len()',
        poke=['{p}.push(900)'],
    ),
    'strs': dict(
        type='[String]', decl='', quiet=True,
        mk='["a{{i}}", "b{{i}}"]',
        show='''    var s = "["
    for x in v {
        s = "{s}{x} "
    }
    return "{s}]"''',
        scal='    return v.len()',
        poke=['{p}.push("zz")'],
    ),
    'row': dict(
        peek='id',
        type='Row', decl=ROW_MARKED, quiet=True,
        mk='Row({i}, [1.5, 2.5], "r{{i}}")',
        show='    return row_text(v)',
        scal='    return v.id + v.cells.len()',
        poke=['{p}.cells.push(9.5)', '{p}.id = {p}.id + 1000'],
        # a part of the value given beside it: the callee reads the part
        # after it kept the whole
        methods='''    func keep_part(p: Row, cs: [Float]) -> Int {
        self.kept.push(p.copy())
        self.poke_last()
        var t = 0
        for c in cs {
            t += 1
        }
        return t + cs.len()
    }
''',
        sinks=[
            ('s_fwd_part', '', '', '''        self.n += self.keep_part(p, p.cells)'''),
        ],
        callers=[
            ('part_arg', '''    val a = mk_{N}({i})
    println("part {s.keep_part(a, a.cells)}")'''),
        ],
    ),
    'rows': dict(
        type='[Row]', decl=ROW, quiet=True,
        mk='[Row({i}, [0.5], "x{{i}}"), Row({i} + 1, [], "y")]',
        show='''    var s = "["
    for x in v {
        s = "{s}{row_text(x)} "
    }
    return "{s}]"''',
        scal='    return v.len()',
        poke=['{p}.push(Row(55, [5.5], "p"))', '{p}[0].cells.push(4.5)',
              '{p}[0].cells[0] = {p}[0].cells[0] + 70.0'],
        both='(x: Row, k: Int) -> String {\n    return "{k} {row_text(x)}"\n}',
    ),
    'nest': dict(
        type='[[Int]]', decl='', quiet=True,
        mk='[[{i}], [{i}, 2]]',
        show='''    var s = "["
    for x in v {
        s = "{s}{x.len()}:"
        for y in x {
            s = "{s}{y} "
        }
    }
    return "{s}]"''',
        scal='    return v.len()',
        poke=['{p}.push([7])', '{p}[0].push(8)', '{p}[0][0] = {p}[0][0] + 70'],
        both='(x: [Int], k: Int) -> String {\n    var t = "{k}:"\n    for y in x {\n        t = "{t}{y} "\n    }\n    return t\n}',
    ),
    'bag': dict(
        peek='n',
        type='Bag', quiet=True,
        decl=ROW + '''
object Bag {
    var rows: [Row]
    var tags: [String]
    var extra: [Int]?
    var n: Int
    init(n: Int, rows: [Row], tags: [String]) {
        self.n = n
        self.rows = rows.copy()
        self.tags = tags.copy()
        self.extra = null
        if n % 2 == 0 {
            self.extra = [n, n]
        }
    }
    func mark(var hub: Hub) {
        hub.set(self)
    }
}
''',
        mk='Bag({i}, [Row({i}, [3.5], "b")], ["t{{i}}"])',
        show='''    var s = "Bag({v.n},"
    for x in v.rows {
        s = "{s}{row_text(x)} "
    }
    for t in v.tags {
        s = "{s}{t} "
    }
    if v.extra != null {
        s = "{s}+{v.extra.len()}"
    }
    return "{s})"''',
        scal='    return v.n + v.rows.len() + v.tags.len()',
        poke=['{p}.tags.push("k")', '{p}.rows.push(Row(66, [], "q"))', '{p}.n = {p}.n + 100'],
    ),
    # an interface value: one of its objects, inline or in a cell
    'face': dict(
        type='Face', quiet=True,
        decl='''interface Face {
    readonly func text() -> String
    readonly func size() -> Int
    func grow()
}

object FaceSmall impl Face {
    var id: Int
    var cells: [Float]
    init(id: Int) {
        self.id = id
        self.cells = [1.5]
    }
    readonly func text() -> String {
        return "small {self.id} {self.cells.len()}"
    }
    readonly func size() -> Int {
        return self.cells.len()
    }
    func grow() {
        self.cells.push(2.5)
        self.id = self.id + 1000
    }
}

object FaceWide impl Face {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    var names: [String]
    init(n: Int) {
        self.a = n
        self.b = n
        self.c = n
        self.d = n
        self.e = n
        self.f = n
        self.g = n
        self.h = n
        self.names = ["w{n}"]
    }
    readonly func text() -> String {
        var s = "wide {self.a} {self.h}"
        for x in self.names {
            s = "{s} {x}"
        }
        return s
    }
    readonly func size() -> Int {
        return self.names.len()
    }
    func grow() {
        self.names.push("g")
        self.h = self.h + 1
    }
}

func face_of(i: Int) -> Face {
    if i % 2 == 0 {
        return FaceSmall(i)
    }
    return FaceWide(i)
}
''',
        mk='face_of({i})',
        show='    return v.text()',
        scal='    return v.size()',
        poke=['{p}.grow()'],
    ),
    # an enum with payloads: the glue switches on the tag
    'cell': dict(
        type='Cell', quiet=True,
        decl=ROW + '''
enum Cell {
    Num(Int),
    Text(String),
    Many([Int]),
    Rowed(Row),
    Pair(String, [String])
}

func cell_of(i: Int) -> Cell {
    if i % 5 == 0 {
        return Cell.Num(i)
    }
    if i % 5 == 1 {
        return Cell.Text("t{i}")
    }
    if i % 5 == 2 {
        return Cell.Many([i, i + 1])
    }
    if i % 5 == 3 {
        return Cell.Rowed(Row(i, [2.5], "c{i}"))
    }
    return Cell.Pair("p{i}", ["x", "y{i}"])
}

func cell_text(v: Cell) -> String {
    var out = "?"
    match v {
        Cell.Num(n) -> {
            out = "Num({n})"
        }
        Cell.Text(t) -> {
            out = "Text({t})"
        }
        Cell.Many(xs) -> {
            out = "Many("
            for x in xs {
                out = "{out}{x} "
            }
            out = "{out})"
        }
        Cell.Rowed(r) -> {
            out = "Rowed({row_text(r)})"
        }
        Cell.Pair(a, bs) -> {
            out = "Pair({a},{bs.len()})"
        }
    }
    return out
}

func cell_size(v: Cell) -> Int {
    var n = 0
    match v {
        Cell.Num(k) -> {
            n = k
        }
        Cell.Text(t) -> {
            n = t.len()
        }
        Cell.Many(xs) -> {
            n = xs.len()
        }
        Cell.Rowed(r) -> {
            n = r.id
        }
        Cell.Pair(a, bs) -> {
            n = a.len() + bs.len()
        }
    }
    return n
}
''',
        mk='cell_of({i})',
        show='    return cell_text(v)',
        scal='    return cell_size(v)',
        poke=['{p} = Cell.Many([7, 8, 9])'],
        # the copy inside an arm of a match on the parameter, whose
        # payloads the arm reads before or after it
        sinks=[
            ('s_match_keep', '', '', '''        match p {
            Cell.Many(xs) -> {
                self.n += xs.len()
                self.kept.push(p.copy())
            }
            Cell.Text(t) -> {
                self.kept.push(p.copy())
                self.poke_last()
                self.n += t.len()
            }
            Cell.Rowed(r) -> {
                self.s_push(p)
            }
            Cell.Pair(a, bs) -> {
                self.s_push(p)
                self.poke_last()
                self.n += bs.len()
            }
            Cell.Num(k) -> {
                self.n += k
            }
        }'''),
        ],
        callers=[
            ('match_arm', '''    val a = mk_{N}({i})
    match a {
        Cell.Many(xs) -> {
            println("arm {xs.len()}")
            s.{M}(a{X})
        }
        Cell.Pair(t, bs) -> {
            s.{M}(a{X})
            s.poke_all()
            println("arm {t} {bs.len()}")
        }
        Cell.Text(t) -> {
            s.{M}(a{X})
        }
        Cell.Rowed(r) -> {
            s.{M}(a{X})
            s.poke_all()
            println("arm {row_text(r)}")
        }
        Cell.Num(k) -> {
            println("num {k}")
        }
    }'''),
        ],
    ),
    # an enum that holds itself: the payload is in a box, and the variant
    # of a cleared value (tag 0) is the one with boxes
    'tree': dict(
        type='Tree', quiet=True,
        decl='''enum Tree {
    Node(Tree, Tree),
    Leaf(Int),
    Tag(String, Tree)
}

func tree_of(i: Int) -> Tree {
    if i % 3 == 0 {
        return Tree.Leaf(i)
    }
    if i % 3 == 1 {
        return Tree.Node(Tree.Leaf(i), Tree.Tag("t{i}", Tree.Leaf(1)))
    }
    return Tree.Tag("x{i}", Tree.Node(Tree.Leaf(1), Tree.Leaf(i)))
}

func tree_text(v: Tree) -> String {
    var out = "?"
    match v {
        Tree.Node(a, b) -> {
            out = "({tree_text(a)} {tree_text(b)})"
        }
        Tree.Leaf(n) -> {
            out = "{n}"
        }
        Tree.Tag(t, a) -> {
            out = "{t}:{tree_text(a)}"
        }
    }
    return out
}

func tree_size(v: Tree) -> Int {
    var n = 0
    match v {
        Tree.Node(a, b) -> {
            n = tree_size(a) + tree_size(b)
        }
        Tree.Leaf(k) -> {
            n = 1
        }
        Tree.Tag(t, a) -> {
            n = 1 + tree_size(a)
        }
    }
    return n
}
''',
        mk='tree_of({i})',
        show='    return tree_text(v)',
        scal='    return tree_size(v)',
        poke=['{p} = Tree.Tag("poked", Tree.Leaf(5))'],
    ),
    # an instance of a generic object
    'crate': dict(
        type='Crate[[Int]]', quiet=True,
        decl='''object Crate[T] {
    var item: T
    var tag: Int
    init(item: T, tag: Int) {
        self.item = item.copy()
        self.tag = tag
    }
}
''',
        mk='Crate([{i}, 2], {i})',
        show='''    var s = "Crate({v.tag},"
    for x in v.item {
        s = "{s}{x} "
    }
    return "{s})"''',
        scal='    return v.tag + v.item.len()',
        poke=['{p}.item.push(5)', '{p}.tag = {p}.tag + 100'],
    ),
    # --- a copy or a drop of these can be seen: never moved ---------------
    # (a payload of the enum has a drop block)
    'lcell': dict(
        type='LCell', quiet=False,
        decl='''object Loudy {
    var id: Int
    var cells: [Float]
    init(id: Int) {
        self.id = id
        self.cells = [1.5]
    }
    drop {
        println("drop loudy {self.id}")
    }
}

enum LCell {
    Plain(Int),
    Noisy(Loudy),
    Words([String])
}

func lcell_of(i: Int) -> LCell {
    if i % 3 == 0 {
        return LCell.Plain(i)
    }
    if i % 3 == 1 {
        return LCell.Noisy(Loudy(i))
    }
    return LCell.Words(["w{i}"])
}

func lcell_text(v: LCell) -> String {
    var out = "?"
    match v {
        LCell.Plain(n) -> {
            out = "Plain({n})"
        }
        LCell.Noisy(l) -> {
            out = "Noisy({l.id})"
        }
        LCell.Words(ws) -> {
            out = "Words({ws.len()})"
        }
    }
    return out
}
''',
        mk='lcell_of({i})',
        show='    return lcell_text(v)',
        scal='    return lcell_text(v).len()',
        poke=['{p} = LCell.Words(["a", "b"])'],
    ),
    # (the instance of the generic object holds an object with a drop block)
    'lcrate': dict(
        type='Crate[Loudy]', quiet=False,
        decl='''object Loudy {
    var id: Int
    var cells: [Float]
    init(id: Int) {
        self.id = id
        self.cells = [1.5]
    }
    drop {
        println("drop loudy {self.id}")
    }
}

object Crate[T] {
    var item: T
    var tag: Int
    init(item: T, tag: Int) {
        self.item = item.copy()
        self.tag = tag
    }
}
''',
        mk='Crate(Loudy({i}), {i})',
        show='    return "Crate({v.tag},{v.item.id},{v.item.cells.len()})"',
        scal='    return v.tag',
        poke=['{p}.item.cells.push(2.5)', '{p}.tag = {p}.tag + 100'],
    ),
    # (one of the objects of the interface has a drop block)
    'noisy': dict(
        type='Noisy', quiet=False,
        decl='''interface Noisy {
    readonly func text() -> String
    readonly func size() -> Int
    func grow()
}

object NoisySmall impl Noisy {
    var id: Int
    var cells: [Float]
    init(id: Int) {
        self.id = id
        self.cells = [1.5]
    }
    readonly func text() -> String {
        return "small {self.id} {self.cells.len()}"
    }
    readonly func size() -> Int {
        return self.cells.len()
    }
    func grow() {
        self.cells.push(2.5)
        self.id = self.id + 1000
    }
}

object NoisyWide impl Noisy {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    var names: [String]
    init(n: Int) {
        self.a = n
        self.b = n
        self.c = n
        self.d = n
        self.e = n
        self.f = n
        self.g = n
        self.h = n
        self.names = ["w{n}"]
    }
    readonly func text() -> String {
        var s = "wide {self.a} {self.h}"
        for x in self.names {
            s = "{s} {x}"
        }
        return s
    }
    readonly func size() -> Int {
        return self.names.len()
    }
    func grow() {
        self.names.push("g")
        self.h = self.h + 1
    }
    drop {
        println("drop wide {self.a} {self.names.len()}")
    }
}

func noisy_of(i: Int) -> Noisy {
    if i % 2 == 0 {
        return NoisySmall(i)
    }
    return NoisyWide(i)
}
''',
        mk='noisy_of({i})',
        show='    return v.text()',
        scal='    return v.size()',
        poke=['{p}.grow()'],
    ),
    'loud': dict(
        peek='id',
        type='Loud', quiet=False,
        decl='''object Loud {
    var id: Int
    var cells: [Float]
    init(id: Int, cells: [Float]) {
        self.id = id
        self.cells = cells.copy()
    }
    drop {
        println("drop loud {self.id} {self.cells.len()}")
    }
    func mark(var hub: Hub) {
        hub.set(self)
    }
}
''',
        mk='Loud({i}, [1.5])',
        show='    return "Loud({v.id},{v.cells.len()})"',
        scal='    return v.id',
        poke=['{p}.cells.push(2.5)', '{p}.id = {p}.id + 1000'],
    ),
    'cop': dict(
        peek='id',
        type='Cop', quiet=False,
        decl='''object Cop {
    var id: Int
    var cells: [Float]
    init(id: Int, cells: [Float]) {
        self.id = id
        self.cells = cells.copy()
    }
    copy {
        println("copy cop {self.id}")
        self.id = self.id + 1
    }
    func mark(var hub: Hub) {
        hub.set(self)
    }
}
''',
        mk='Cop({i} * 10, [1.5])',
        show='    return "Cop({v.id},{v.cells.len()})"',
        scal='    return v.id',
        poke=['{p}.cells.push(2.5)'],
    ),
    'hand': dict(
        peek='id',
        type='Hand', quiet=False,
        decl='''object Cnt {
    var id: Int
    init(id: Int) {
        self.id = id
    }
    drop {
        println("drop cnt {self.id}")
    }
}

object Hand {
    var id: Int
    var h: shared Cnt
    var cells: [Float]
    init(id: Int, cells: [Float]) {
        self.id = id
        self.h = shared Cnt(id)
        self.cells = cells.copy()
    }
    func mark(var hub: Hub) {
        hub.set(self)
    }
}
''',
        mk='Hand({i}, [1.5])',
        show='    return "Hand({v.id},{v.h.id},{v.cells.len()})"',
        scal='    return v.id',
        poke=['{p}.cells.push(2.5)', '{p}.h.id = {p}.h.id + 1000'],
    ),
    'opt': dict(
        type='[Int]?', decl='', quiet=True,
        mk='opt_of({i})',
        show='''    if v == null {
        return "null"
    }
    var s = "["
    for x in v {
        s = "{s}{x} "
    }
    return "{s}]"''',
        scal='''    if v == null {
        return 0
    }
    return v.len()''',
        poke=['{p} = [1, 2, 3]'],
        extra='''func opt_of(i: Int) -> [Int]? {
    if i % 3 == 0 {
        return null
    }
    return [i, i]
}
''',
    ),
}

# ---------------------------------------------------------------- the sinks
#
# Methods of `Sink` that are given a T. {T} is the type, {N} its name. Each
# is (name, extra parameters, extra arguments for a call with Int {i}, body).

SINKS = [
    ('s_push', '', '', '''        self.kept.push(p.copy())'''),
    ('s_field', '', '', '''        self.one = p.copy()'''),
    ('s_cond', ', c: Bool', ', {i} % 2 == 0', '''        if c {
            self.kept.push(p.copy())
        }
        self.n += 1'''),
    ('s_read_before', '', '', '''        self.n += scal_{N}(p)
        println("before {show_{N}(p)}")
        self.kept.push(p.copy())'''),
    ('s_read_after', '', '', '''        self.kept.push(p.copy())
        self.n += scal_{N}(p)'''),
    ('s_show_after', '', '', '''        self.kept.push(p.copy())
        self.poke_last()
        println("after {show_{N}(p)}")'''),
    ('s_twice', '', '', '''        self.kept.push(p.copy())
        self.one = p.copy()'''),
    ('s_twice_poke', '', '', '''        self.kept.push(p.copy())
        self.poke_last()
        self.one = p.copy()'''),
    ('s_loop', ', k: Int', ', {i} % 3', '''        for j in range(k) {
            self.kept.push(p.copy())
        }'''),
    ('s_while', ', k: Int', ', {i} % 3', '''        var j = 0
        while j < 5 {
            if j == k {
                self.kept.push(p.copy())
                break
            }
            j += 1
        }
        self.n += j'''),
    ('s_early', ', c: Bool', ', {i} % 2 == 1', '''        if c {
            self.n += 100
            return
        }
        self.kept.push(p.copy())'''),
    ('s_both', ', c: Bool', ', {i} % 2 == 0', '''        if c {
            self.kept.push(p.copy())
        } else {
            self.one = p.copy()
        }
        self.n += 1'''),
    ('s_branch_read', ', c: Bool', ', {i} % 2 == 0', '''        if c {
            self.kept.push(p.copy())
        } else {
            self.n += scal_{N}(p)
        }'''),
    ('s_ptr', '', '', '''        val q: *{T} = p
        self.kept.push(p.copy())
        self.poke_last()
        println("ptr {peekp_{N}(q)}")'''),
    ('s_defer', '', '', '''        defer println("defer {show_{N}(p)}")
        self.kept.push(p.copy())
        self.poke_last()'''),
    ('s_lambda', '', '', '''        self.n += twice(func() -> Int { return scal_{N}(p) })
        self.kept.push(p.copy())'''),
    ('s_lambda_after', '', '', '''        self.kept.push(p.copy())
        self.poke_last()
        self.n += twice(func() -> Int { return scal_{N}(p) })'''),
    ('s_local', '', '', '''        val q = p.copy()
        self.n += scal_{N}(q)
        self.kept.push(q.copy())
        self.poke_last()
        println("local {show_{N}(q)}")'''),
    ('s_nested', '', '', '''        self.s_push(p.copy())
        self.n += 1'''),
    ('s_forward', '', '', '''        self.s_push(p)'''),
    ('s_forward_read', '', '', '''        self.s_push(p)
        self.poke_last()
        println("fwd {show_{N}(p)}")'''),
    ('s_shared', '', '', '''        val h = shared p.copy()
        self.hs.push(h)'''),
    ('s_stash', '', '', '''        self.hub.set(p)
        self.kept.push(p.copy())
        self.poke_last()
        println("stash {self.hub.read()}")'''),
    ('s_two', ', q: {T}', ', mk_{N}({i} + 50)', '''        self.kept.push(p.copy())
        self.poke_last()
        self.kept.push(q.copy())
        self.n += 1'''),
    ('s_two_read', ', q: {T}', ', mk_{N}({i} + 50)', '''        self.kept.push(p.copy())
        self.poke_last()
        self.n += scal_{N}(q)
        println("two {show_{N}(q)}")'''),
    # --- a parameter passed on to a function that keeps it ----------------
    ('s_chain', '', '', '''        self.s_forward(p)'''),
    ('s_chain_cond', ', c: Bool', ', {i} % 2 == 0', '''        if c {
            self.s_forward(p)
        } else {
            self.n += scal_{N}(p)
        }'''),
    ('s_fwd_cond', ', c: Bool', ', {i} % 2 == 0', '''        self.s_cond(p, c)'''),
    ('s_fwd_read_before', '', '', '''        self.n += scal_{N}(p)
        println("before {show_{N}(p)}")
        self.s_push(p)'''),
    ('s_fwd_ret', '', '', '''        self.n += self.s_ret(p)'''),
    ('s_rec', ', k: Int', ', {i} % 3', '''        if k <= 0 {
            self.kept.push(p.copy())
        } else {
            self.s_rec(p, k - 1)
        }'''),
    ('s_ping', ', k: Int', ', {i} % 4', '''        if k <= 0 {
            self.one = p.copy()
        } else {
            self.s_pong(p, k - 1)
        }'''),
    ('s_pong', ', k: Int', ', {i} % 4', '''        if k % 2 == 0 {
            self.kept.push(p.copy())
        } else {
            self.s_ping(p, k - 1)
        }'''),
    ('s_fwd_two', '', '', '''        self.s_two(p, mk_{N}(77))'''),
    ('s_fwd_twice', '', '', '''        self.s_two(p, p)'''),
    ('s_fwd_loop', ', k: Int', ', {i} % 3', '''        for j in range(k) {
            self.s_push(p)
        }'''),
    ('s_fwd_defer', '', '', '''        defer println("defer {show_{N}(p)}")
        self.s_push(p)
        self.poke_last()'''),
    ('s_fwd_both', ', c: Bool', ', {i} % 2 == 0', '''        if c {
            self.s_push(p)
        } else {
            self.one = p.copy()
        }
        self.n += 1'''),
    ('s_fwd_then_copy', '', '', '''        self.s_push(p)
        self.poke_last()
        self.one = p.copy()'''),
    ('s_copy_then_fwd', '', '', '''        self.one = p.copy()
        self.s_push(p)'''),
    ('s_fwd_free', '', '', '''        self.n += keep_count(p)'''),
    # (the other argument is worked out in blocks of its own, between the
    # start of a hold on `p` and the call)
    ('s_fwd_blocks', ', c: Bool', ', {i} % 2 == 0', '''        self.s_cond(p, c or self.n > 100000)
        self.poke_last()'''),
]

SINK_HEAD = '''object Sink {
    var kept: [{T}]
    var one: {TOPT}
    var hs: [shared {TS}]
    var n: Int
{HUB_FIELD}    init() {
        self.kept = []
        self.one = {ONE0}
        self.hs = []
        self.n = 0
{HUB_INIT}    }
    func s_ret(p: {T}) -> Int {
        self.kept.push(p.copy())
        self.poke_last()
        return self.kept.len()
    }
    func poke_last() {
        if self.kept.len() > 0 {
            val at = self.kept.len() - 1
{POKE_LAST}
        }
    }
    func poke_all() {
        for at in range(self.kept.len()) {
{POKE_LAST}
        }
    }
    func dump(tag: String) {
        var s = "{tag} n={self.n} kept="
        for r in self.kept {
            s = "{s}{show_{N}(r)};"
        }
{DUMP_ONE}
        println("{s} hs={self.hs.len()}")
    }
'''

# ------------------------------------------------------------- the callers
#
# A scenario is a function `sc_K(var s: Sink)`. {M} is a sink method, {X}
# the extra arguments of a call, {i} a number.

CALLERS = [
    # (name, body lines)
    ('temp', '''    s.{M}(mk_{N}({i}){X})'''),
    ('temp_inline', '''    s.{M}({MK}{X})'''),
    ('last_use', '''    val a = mk_{N}({i})
    s.{M}(a{X})'''),
    ('last_use_read_before', '''    val a = mk_{N}({i})
    println("pre {show_{N}(a)} {scal_{N}(a)}")
    s.{M}(a{X})'''),
    ('used_after', '''    val a = mk_{N}({i})
    s.{M}(a{X})
    s.poke_all()
    println("post {show_{N}(a)}")'''),
    ('var_poked', '''    var a = mk_{N}({i})
{POKE_A}
    s.{M}(a{X})'''),
    ('var_poked_after', '''    var a = mk_{N}({i})
    s.{M}(a{X})
{POKE_A}
    println("post {show_{N}(a)}")'''),
    ('loop_local', '''    val a = mk_{N}({i})
    for j in range(2) {
        s.{M}(a{X})
        s.poke_all()
    }'''),
    ('loop_temp', '''    for j in range(2) {
        s.{M}(mk_{N}({i} + j){X})
    }'''),
    ('branch_else_read', '''    val a = mk_{N}({i})
    if {i} % 2 == 0 {
        s.{M}(a{X})
    } else {
        println("else {show_{N}(a)}")
    }'''),
    ('branch_then_read', '''    val a = mk_{N}({i})
    if {i} % 2 == 0 {
        s.{M}(a{X})
        s.poke_all()
    }
    println("then {show_{N}(a)}")'''),
    ('pointer', '''    val a = mk_{N}({i})
    val q: *{T} = a
    s.{M}(a{X})
    s.poke_all()
    println("q {peekp_{N}(q)}")'''),
    ('closure_before', '''    val a = mk_{N}({i})
    println("cl {twice(func() -> Int { return scal_{N}(a) })}")
    s.{M}(a{X})'''),
    ('closure_after', '''    val a = mk_{N}({i})
    s.{M}(a{X})
    s.poke_all()
    println("cl {twice(func() -> Int { return scal_{N}(a) })}")'''),
    ('field', '''    val h = Holder(mk_{N}({i}))
    s.{M}(h.v{X})
    s.poke_all()
    println("field {show_{N}(h.v)}")'''),
    ('element', '''    var l: [{T}] = [mk_{N}({i})]
    s.{M}(l[0]{X})
    s.poke_all()
    println("elem {show_{N}(l[0])}")'''),
    ('defer_read', '''    val a = mk_{N}({i})
    defer println("deferred {show_{N}(a)}")
    s.{M}(a{X})
    s.poke_all()'''),
    ('inner_block', '''    val a = mk_{N}({i})
    if {i} >= 0 {
        val b = mk_{N}({i} + 7)
        s.{M}(a{X})
        s.{M}(b{X})
    }
    s.poke_all()'''),
    ('reassigned', '''    var a = mk_{N}({i})
    s.{M}(a{X})
    s.poke_all()
    a = mk_{N}({i} + 3)
    println("re {show_{N}(a)}")'''),
    ('two_locals', '''    val a = mk_{N}({i})
    val b = mk_{N}({i} + 9)
    s.{M}(a{X})
    s.{M}(b{X})
    s.poke_all()'''),
    ('copy_arg', '''    val a = mk_{N}({i})
    s.{M}(a.copy(){X})
    s.poke_all()
    println("orig {show_{N}(a)}")'''),
    ('ret_local', '''    val b = give_back(s, {i})
    s.poke_all()
    println("back {show_{N}(b)}")'''),
    ('through', '''    through(s, mk_{N}({i}))
    val a = mk_{N}({i} + 1)
    through(s, a)'''),
    ('through_read', '''    val a = mk_{N}({i})
    through(s, a)
    s.poke_all()
    println("thr {show_{N}(a)}")'''),
    ('same_twice', '''    val a = mk_{N}({i})
    s.s_two(a, a)
    s.poke_all()'''),
    ('two_args', '''    val a = mk_{N}({i})
    s.s_two(a, mk_{N}({i} + 1))
    val b = mk_{N}({i} + 2)
    s.s_two_read(mk_{N}({i} + 3), b)'''),
    ('stash_ptr', '''    val a = mk_{N}({i})
    var hub = Hub()
    hub.set(a)
    s.{M}(a{X})
    s.poke_all()
    println("hub {hub.read()}")'''),
    ('stash_self', '''    var a = mk_{N}({i})
    var hub = Hub()
    a.mark(hub)
    s.{M}(a{X})
    s.poke_all()
    println("hub {hub.read()}")'''),
    ('for_break', '''    var l: [{T}] = [mk_{N}({i}), mk_{N}({i} + 1)]
    for x in l {
        s.{M}(x{X})
        break
    }
    s.poke_all()
    println("l {show_{N}(l[0])}")'''),
    ('get_elem', '''    var l: [{T}] = [mk_{N}({i}), mk_{N}({i} + 1)]
    s.{M}(l.get(1){X})
    for x in l {
        s.{M}(x{X})
    }
    s.poke_all()
    println("g {show_{N}(l[0])} {show_{N}(l[1])}")'''),
    ('lent_part', '''    val a = mk_{N}({i})
    println("both {both_{N}(a.get(0), s.s_ret(a))}")'''),
    ('ret_copy', '''    val a = ret_copy(mk_{N}({i}))
    val b = mk_{N}({i} + 1)
    val c = ret_copy(b)
    println("rc {show_{N}(a)} {show_{N}(c)}")'''),
    ('ret_copy_read', '''    var b = mk_{N}({i})
    var c = ret_copy(b)
{POKE_C}
    println("rc {show_{N}(b)} {show_{N}(c)}")'''),
]

OBJ_CALLERS = ('pointer', 'stash_ptr', 'stash_self')

HUB = '''object Hub {
    var q: ?*{T}
    init() {
        self.q = null
    }
    func set(p: *{T}) {
        self.q = p
    }
    func read() -> Int {
        if self.q != null {
            return self.q.{PEEK}
        }
        return -1
    }
}
'''

HELPERS = '''func twice(f: func() -> Int) -> Int {
    return f() + f()
}

object Holder {
    var v: {T}
    init(v: {T}) {
        self.v = v.copy()
    }
}

func ret_copy(p: {T}) -> {T} {
    return p.copy()
}

func through(var s: Sink, p: {T}) {
    s.{THROUGH}(p{THROUGH_X})
}

func keep_count(p: {T}) -> Int {
    var l: [{T}] = []
    l.push(p.copy())
    return l.len() + scal_{N}(l[0])
}

func give_back(var s: Sink, i: Int) -> {T} {
    val a = mk_{N}(i)
    s.s_push(a)
    return a
}
'''


# A list inside a kept value that a method can walk while another method
# pushes to it (#2315). The push fits when the list has room and stops the
# program when it does not, so room that a handed-over value kept and its
# copy would not have shows as a build that goes on where the other stops.
# (list walked, push to it), with {p} the kept value.
ROOM = {
    'ints': ('{p}', '{p}.push(900)'),
    'strs': ('{p}', '{p}.push("zz")'),
    'nest': ('{p}[0]', '{p}[0].push(8)'),
    'rows': ('{p}[0].cells', '{p}[0].cells.push(4.5)'),
    'row': ('{p}.cells', '{p}.cells.push(9.5)'),
    'loud': ('{p}.cells', '{p}.cells.push(2.5)'),
    'cop': ('{p}.cells', '{p}.cells.push(2.5)'),
    'hand': ('{p}.cells', '{p}.cells.push(2.5)'),
    'bag': ('{p}.tags', '{p}.tags.push("k")'),
    'crate': ('{p}.item', '{p}.item.push(5)'),
    'lcrate': ('{p}.item.cells', '{p}.item.cells.push(2.5)'),
}

ROOM_METHODS = '''    func room_grow(at: Int) {
        {GROW}
    }
    func room_walk(k: Int) {
        if self.kept.len() == 0 {
            return
        }
        val at = k % self.kept.len()
        var n = 0
        for x in {WALK} {
            if n == 0 {
                self.room_grow(at)
            }
            n = n + 1
        }
        println("room {at} walked {n}")
    }
'''


def sub(text, **kw):
    for k, v in kw.items():
        text = text.replace('{' + k + '}', v)
    return text


def indent(lines, n):
    pad = ' ' * n
    return '\n'.join(pad + ln for ln in lines)


class Program:
    def __init__(self, seed, kind=None, sinks=None, callers=None):
        r = random.Random(f'keepmove-{seed}')
        self.kind = kind or r.choice(sorted(TYPES))
        t = TYPES[self.kind]
        self.t = t
        self.N = self.kind
        self.T = t['type']
        opt = self.T.endswith('?')
        self.sinks = [s for s in SINKS] + t.get('sinks', [])
        own_callers = CALLERS + t.get('callers', [])
        # a pointer to an optional or to a list is not always expressible:
        # the pointer shapes are kept for objects
        if 'peek' not in t:
            self.sinks = [s for s in self.sinks if s[0] not in ('s_ptr', 's_stash')]
        names = [s[0] for s in self.sinks]
        n = r.randint(6, 14)
        self.scenarios = []
        for k in range(n):
            if callers is not None:
                cname = callers[k % len(callers)]
                c = [x for x in own_callers if x[0] == cname][0]
            else:
                c = r.choice(own_callers)
            if c[0] in OBJ_CALLERS and 'peek' not in t:
                c = CALLERS[0]
            if c[0] == 'lent_part' and 'both' not in t:
                c = CALLERS[2]
            if c[0] in ('for_break', 'get_elem') and opt:
                c = CALLERS[2]
            if sinks is not None:
                m = [s for s in self.sinks if s[0] == sinks[k % len(sinks)]][0]
            else:
                m = r.choice(self.sinks)
            self.scenarios.append((c, m, r.randint(1, 40)))
        self.through = r.choice([s for s in self.sinks if s[0] in
                                 ('s_push', 's_field', 's_read_after', 's_cond', 's_forward')])
        self.opt = opt
        self.room_at = r.randint(0, 40)
        assert names

    def poke(self, place, n):
        return indent([sub(p, p=place) for p in self.t['poke']], n)

    def render(self):
        t, N, T = self.t, self.N, self.T
        out = []
        if t['decl']:
            out.append(t['decl'])
        if t.get('extra'):
            out.append(t['extra'])
        if N in ROOM:
            # every other value has been pushed to: its lists have room
            out.append(f'func mk_{N}(i: Int) -> {T} {{\n    var v = {sub(t["mk"], i="i")}\n'
                       f'    if i % 2 == 1 {{\n{self.poke("v", 8)}\n    }}\n    return v\n}}\n')
        else:
            out.append(f'func mk_{N}(i: Int) -> {T} {{\n    return {sub(t["mk"], i="i")}\n}}\n')
        out.append(f'func show_{N}(v: {T}) -> String {{\n{t["show"]}\n}}\n')
        out.append(f'func scal_{N}(v: {T}) -> Int {{\n{t["scal"]}\n}}\n')
        topt = T if self.opt else T + '?'
        ts = T[:-1] if self.opt else T
        dump_one = ('        s = "{s} one={show_' + N + '(self.one)}"' if self.opt else
                    '        if self.one != null {\n            s = "{s} one={show_' + N +
                    '(self.one)}"\n        }')
        obj = 'peek' in t
        if obj:
            out.append(sub(HUB, T=T, PEEK=t['peek']))
        if 'both' in t:
            out.append(f'func both_{N}{t["both"]}\n')
        head = sub(SINK_HEAD, T=T, N=N, TOPT=topt, TS=ts, ONE0='null',
                   HUB_FIELD='    var hub: Hub\n' if obj else '',
                   HUB_INIT='        self.hub = Hub()\n' if obj else '',
                   POKE_LAST=self.poke('self.kept[at]', 12), DUMP_ONE=dump_one)
        body = [head]
        for name, params, _, code in self.sinks:
            if name == 's_shared' and self.opt:
                continue
            body.append(f'    func {name}(p: {T}{sub(params, T=T)}) {{\n{sub(code, T=T, N=N)}\n    }}\n')
        if t.get('methods'):
            body.append(t['methods'])
        if N in ROOM:
            body.append(sub(ROOM_METHODS, WALK=sub(ROOM[N][0], p='self.kept[at]'),
                            GROW=sub(ROOM[N][1], p='self.kept[at]')))
        body.append('}\n')
        out.append('\n'.join(body))
        tx = sub(self.through[2], i='7', N=N)
        if obj:
            out.append(f'func peekp_{N}(p: *{T}) -> Int {{\n    return p.{t["peek"]}\n}}\n')
        out.append(sub(HELPERS, T=T, N=N, THROUGH=self.through[0], THROUGH_X=tx))
        calls = []
        for k, (c, m, i) in enumerate(self.scenarios):
            mname = m[0]
            if mname == 's_shared' and self.opt:
                mname = 's_push'
                m = self.sinks[0]
            x = sub(m[2], i=str(i), N=N)
            text = sub(c[1], M=mname, X=x, N=N, T=T, i=str(i),
                       MK=sub(t['mk'], i=str(i)),
                       POKE_A=self.poke('a', 4), POKE_C=self.poke('c', 4))
            out.append(f'func sc_{k}(var s: Sink) {{\n{text}\n}}\n')
            calls.append(f'    sc_{k}(s)\n    s.dump("{k} {c[0]} {mname}")')
        room = f'\n    s.room_walk({self.room_at})\n    s.dump("room")' if N in ROOM else ''
        out.append('func main() {\n    var s = Sink()\n' + '\n'.join(calls) + room +
                   '\n    s.poke_all()\n    s.dump("end")\n}\n')
        return '\n'.join(out)


# --------------------------------------------------------------- the check

MOVE = re.compile(r'^keep-move: .* hands ', re.M)


def build(ironc, src, exe, skip, debug=False):
    env = dict(os.environ)
    env['IRON_KEEP_MOVE_REPORT'] = '1'
    if skip:
        env['IRON_LIR_SKIP'] = 'keepmove'
    else:
        env.pop('IRON_LIR_SKIP', None)
    try:
        p = subprocess.run([ironc, 'build', '--borrow-check=off'] + (['--debug', '--no-check-overflow'] if debug else []) +
                           [os.path.basename(src), '-o', exe],
                           cwd=os.path.dirname(src), env=env, capture_output=True, text=True,
                           timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', 'the build did not end in 300 s'
    return p.returncode, p.stdout + p.stderr


def run(exe, valgrind):
    cmd = [exe]
    if valgrind:
        cmd = ['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite,indirect',
               '--error-exitcode=97'] + cmd
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', '', ''
    return p.returncode, p.stdout, p.stderr


def check(args):
    ironc, outdir, seed, valgrind, prog = args
    d = os.path.join(outdir, f's{seed}')
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, 'p.iron')
    text = (prog or Program(seed)).render()
    with open(src, 'w') as f:
        f.write(text)
    rc_on, log_on = build(ironc, src, os.path.join(d, 'on'), False)
    rc_off, log_off = build(ironc, src, os.path.join(d, 'off'), True)
    if rc_on != 0 or rc_off != 0:
        if rc_on != 0 and rc_off != 0:
            first = [ln for ln in log_off.splitlines() if ln.startswith('error')][:1]
            return seed, 'rejected', 0, first[0] if first else log_off[:200]
        return seed, 'fail', 0, f'builds differ: with {rc_on}, without {rc_off}\n{log_on[-600:]}'
    moves = len(MOVE.findall(log_on))
    if MOVE.findall(log_off):
        return seed, 'fail', moves, 'IRON_LIR_SKIP=keepmove still moved'
    a = run(os.path.join(d, 'on'), False)
    b = run(os.path.join(d, 'off'), False)
    if a[:2] != b[:2]:
        return seed, 'fail', moves, f'output differs (exit {a[0]} / {b[0]})'
    # the build a program is debugged in stops where the default build stops
    rc_dbg, log_dbg = build(ironc, src, os.path.join(d, 'dbg'), False, debug=True)
    if rc_dbg != 0:
        return seed, 'fail', moves, f'the --debug build fails: {rc_dbg}\n{log_dbg[-600:]}'
    if MOVE.findall(log_dbg):
        return seed, 'fail', moves, 'the --debug build moved'
    c = run(os.path.join(d, 'dbg'), False)
    if a[:2] != c[:2]:
        return seed, 'fail', moves, f'output differs from the --debug build (exit {a[0]} / {c[0]})'
    if valgrind:
        for name in ('on', 'off'):
            v = run(os.path.join(d, name), True)
            if v[0] != b[0] or v[1] != b[1]:
                return seed, 'fail', moves, f'valgrind ({name}): exit {v[0]}\n{v[2][-1500:]}'
    return seed, 'ok', moves, ''


def main(argv):
    if len(argv) >= 3 and argv[1] == '--print':
        print(Program(int(argv[2])).render())
        return 0
    if len(argv) < 4:
        print(__doc__)
        return 2
    ironc, outdir, seed = os.path.abspath(argv[1]), os.path.abspath(argv[2]), int(argv[3])
    rest = argv[4:]
    count = int(rest[0]) if rest and rest[0].isdigit() else 1
    jobs = int(rest[rest.index('-j') + 1]) if '-j' in rest else 1
    valgrind = '--no-valgrind' not in rest and shutil.which('valgrind') is not None
    keep = '--keep' in rest
    os.makedirs(outdir, exist_ok=True)
    work = [(ironc, outdir, s, valgrind, None) for s in range(seed, seed + count)]
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(check, work))
    fails = rejected = moves = moved_programs = 0
    for s, verdict, n, note in results:
        d = os.path.join(outdir, f's{s}')
        moves += n
        moved_programs += 1 if n else 0
        if verdict == 'fail':
            fails += 1
            print(f'FAIL seed {s}: {note}')
            os.makedirs(os.path.join(outdir, 'fail'), exist_ok=True)
            shutil.copy(os.path.join(d, 'p.iron'), os.path.join(outdir, 'fail', f's{s}.iron'))
        elif verdict == 'rejected':
            rejected += 1
            print(f'rejected seed {s}: {note}')
        if not keep and verdict != 'fail':
            shutil.rmtree(d, ignore_errors=True)
    print(f'keep_move_fuzz: {count} programs, {fails} failed, {rejected} rejected by ironc, '
          f'{moves} arguments handed over in {moved_programs} programs'
          f'{"" if valgrind else " (no valgrind)"}')
    if '--expect-moves' in rest and moves == 0:
        print('no argument was handed over: the pass is off or the shapes no longer match')
        return 1
    # a program ironc rejects tests nothing: the generator is wrong
    return 1 if fails or rejected else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
