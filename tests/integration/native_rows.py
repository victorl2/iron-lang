#!/usr/bin/env python3
"""Lists kept in columns that are given to C (#3601).

A native function (one of the standard library without a body, an `extern
func`) is C written by hand, and knows a list as whole elements. The programs
below give it lists declared `layout: soa` in every way a value can hold one,
and take lists back from it. Each is built as it is and with `layout: soa`
taken out: both must run and print the same, clean under valgrind when that
is installed. The C side is native_rows/native.c.

The programs: `extern func`s; lists C reaches behind an address or through a
function value, which stay in rows (#3650); functions of raylib, called and as function
values; a library that calls C, with the list in columns on either side; and
the natives of a module `Rows` this test adds to a copy of the standard
library, which take a list as `var` (none of the real ones takes a list of
objects so) and an element by its address. The last one also grows a list
while an element of it is lent, which must stop the program.

They are built with the borrow checker off: a checked function may not call an
`extern func`, and what the C is given does not depend on the checker.

usage: native_rows.py IRONC IRON SOURCE_DIR
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SOA = ", layout: soa"

EXTERN = """-- Every way a value given to an `extern func`, or taken from one, can hold
-- a list of objects by value (#3601). native_rows.py builds this program
-- as it is and with `layout: soa` taken out: both print the same.
object P {
    var x: Int
    var y: Float32
    var z: Int
    init(x: Int, y: Float32, z: Int) {
        self.x = x
        self.y = y
        self.z = z
    }
}
object Holder {
    val name: String
    val ps: [P]
}
object Node {
    val id: Int
    val name: String
    val kids: [Node]
    val mark: Int?
}
enum Slot {
    None,
    Some([P], Int),
}
extern func rowSum(ps: [P]) -> Int
extern func rowNamed(name: String, ps: [P], twice: Bool, add: Float32) -> Int
extern func rowBump(ps: [P])
extern func rowPair(a: [P], b: [P]) -> Int
extern func rowNested(pss: [[P]]) -> Int
extern func rowMaybe(ps: [P]?) -> Int
extern func rowCounted(c: ([P], Int)) -> Int
extern func rowHeld(h: Holder) -> Int
extern func rowHolders(hs: [Holder]) -> Int
extern func rowFixed(pair: [[P]; 2]) -> Int
extern func rowBounded(pair: [[P]; <= 2]) -> Int
extern func rowSlot(slot: Slot) -> Int
extern func rowTree(ns: [Node]) -> Int
extern func rowMake(n: Int) -> [P]
extern func rowMakeMaybe(n: Int) -> [P]?

func columns() -> [P] {
    val ps: [P, layout: soa] = [P(1, Float32(1.5), 10), P(2, Float32(2.5), 20), P(3, Float32(3.5), 30)]
    return ps
}
func show(ps: [P]) {
    for p in ps { print("{p.x},{p.y},{p.z} ") }
    println("{ps.len()}")
}
func apply(f: func([P]) -> Int, ps: [P]) -> Int { return f(ps) }
func leaf(id: Int) -> Node { return Node(id, "a leaf with a long enough name {id}", [], id) }

func main() {
    var ps = columns()
    println("sum {rowSum(ps)}")
    println("literal {rowSum([P(1, Float32(1.0), 1)])}")
    println("temporary {rowSum(columns())}")
    println("function value {apply(rowSum, ps)}")
    val named = rowSum
    println("named {named(ps)}")
    println("other arguments {rowNamed("four", ps, true, Float32(3.0))}")
    println("twice {rowPair(ps, ps)} {rowPair(ps, [P(4, Float32(1.0), 2)])}")
    val none: [P, layout: soa] = []
    println("empty {rowSum(none)}")
    rowBump(ps)
    show(ps)
    ps.push(P(4, Float32(4.5), 40))
    rowBump(ps)
    show(ps)

    println("nested {rowNested([columns(), [P(9, Float32(9.0), 9)], columns()])}")
    val some: [P]? = columns()
    val null_list: [P]? = null
    println("optional {rowMaybe(some)} {rowMaybe(null_list)}")
    println("tuple {rowCounted((columns(), 4))}")
    println("object {rowHeld(Holder("name", columns()))}")
    val hs: [Holder, layout: soa] = [Holder("first", columns()), Holder("second", columns())]
    println("objects {rowHolders(hs)}")
    show(hs[0].ps)
    val rows_of_columns: [Holder] = [Holder("first", columns()), Holder("second", columns())]
    println("rows of columns {rowHolders(rows_of_columns)} {rows_of_columns[1].name}")
    show(rows_of_columns[1].ps)
    println("fixed {rowFixed([columns(), columns()])}")
    val bounded: [[P]; <= 2] = [columns()]
    println("bounded {rowBounded(bounded)}")
    println("payload {rowSlot(Slot.Some(columns(), 5))} {rowSlot(Slot.None)}")
    val kids: [Node, layout: soa] = [leaf(1), leaf(2)]
    val tree: [Node, layout: soa] = [Node(3, "a node with a long enough name", kids.copy(), null), leaf(4)]
    println("tree {rowTree(tree)} {tree[0].kids[1].name}")

    var got = rowMake(3)
    show(got)
    got.push(P(7, Float32(7.0), 7))
    show(got)
    val maybe = rowMakeMaybe(2)
    if maybe != null { show(maybe) }
}
"""

# What C reaches in a way no call converts (#3650): behind an address, or
# as what a function value it calls takes and gives back. Each way has an
# element type of its own, so that one way does not hide another: the C type of
# the parameter (`@` is an object with the list `qs` in it, `$` the element),
# and the expression given for it, where `h` is such an object and `qs` the
# list. All print 102 and the way. The C is `<way>` in native.c.
BEHIND = {
    "behindPointer": ("*unchecked @", "Ptr.of(h)"),
    "behindHandle": ("shared @", "shared @(1, qs.copy())"),
    "behindMaybe": ("?*unchecked @", "Ptr.of(h)"),
    "behindWeak": ("weak @", "handle.weak()", "    val handle = shared @(1, qs.copy())\n"),
    "behindTwo": ("Two", "Two(1, shared @(1, qs.copy()))", "", "object Two {\n    val id: Int\n    val inner: shared @\n}\n"),
    "behindBox": ("Box[@]", "Box(@(1, qs.copy()))"),
    "behindTree": ("Tree", "Tree.Node(Tree.Leaf(qs.copy()), 1)", "", "enum Tree {\n    Leaf([$]),\n    Node(Tree, Int),\n}\n"),
    "behindFace": ("Face", "face", "    val face: Face = @(1, qs.copy())\n", "threadsafe interface Face {\n    readonly func id() -> Int\n}\n"),
    "behindView": ("View[[$]]", "lists.view()", "    val lists: [[$]] = [qs.copy()]\n"),
    "behindVoid": ("*unchecked Void", "Ptr.cast[Void](Ptr.of(qs))"),
    "behindList": ("[shared @]", "[shared @(1, qs.copy())]"),
    "behindMap": ("Map[Int, [$]]", "map", "    var map: Map[Int, [$]] = Map()\n    map.put(1, qs.copy())\n"),
    "calledForList": ("threadsafe func() -> [$]", "give$", "", "func give$() -> [$] {\n    val qs: [$, layout: soa] = [$(1, 10), $(2, 20)]\n    return qs\n}\n"),
    "calledWithList": ("threadsafe func([$]) -> Int", "take$", "", """func take$(given: [$]) -> Int {
    var all: [$, layout: soa] = [$(1, 10)]
    for q in given { all.push(q) }
    val more = given.copy()
    return all.len() * 1000 + more[1].z + given[0].x
}
"""),
}


def behind():
    """The program of the table, and what it prints. A last element type is
    given by value only, and keeps its columns."""
    types, body, says = "", "func main() {\n", ""
    for i, (name, way) in enumerate(BEHIND.items()):
        param, given, before, decl = (*way, "", "")[:4]
        face = " impl Face" if name == "behindFace" else ""
        method = "    readonly func id() -> Int { return self.n }\n" if face else ""
        text = (f"object $ {{\n    val x: Int\n    val z: Int\n}}\nobject @{face} {{\n    val n: Int\n    val qs: [$]\n{method}}}\n"
                f"{decl}extern func {name}(p: {param}) -> Int\nfunc run$() {{\n"
                f"    val qs: [$, layout: soa] = [$(1, 10), $(2, 20)]\n"
                + ("    val h = @(1, qs.copy())\n" if "(h)" in given else "") +
                f"{before}    println(\"{name} {{{name}({given})}} {{qs[1].z}}\")\n"
                + ("    println(\"{h.qs[0].z}\")\n" if name == "behindPointer" else "") + "}\n")
        types += text.replace("$", f"Q{i}").replace("@", f"Holder{i}")
        body += f"    runQ{i}()\n"
        says += f"{name} {SAYS.get(name, 102)} 20\n" + ("77\n" if name == "behindPointer" else "")
    types += """object Made {
    val x: Int
    val z: Int
}
object MadeHolder {
    val n: Int
    val qs: [Made]
}
extern func madeBehind() -> *unchecked MadeHolder
object P {
    val x: Int
    val y: Float32
    val z: Int
}
extern func rowSum(ps: [P]) -> Int
"""
    body += """    val made = madeBehind()
    val mine: [Made, layout: soa] = [Made(1, 10)]
    println("{made.qs[0].x} {made.qs[1].z} {made.qs.copy().len()} {mine[0].z}")
    val ps: [P, layout: soa] = [P(1, Float32(1.5), 10)]
    println("{rowSum(ps)}")
}
"""
    return types + body, says + "5 60 2 10\n113\n"


SAYS = {"behindView": 1021, "calledWithList": 3065}

# The address of an element, taken with `Ptr.of`, is where a run of them
# begins: C is given it with a count, or `Ptr.offset` steps from it (#3650).
# No type says that a list is behind it. Each way has an element type of its
# own (`$`; `@` is an object with the list `qs`): declarations, statements, and
# the expression that must be 102. `C` is the C function of the way.
OWNER = ("object Own$ {\n    val n: Int\n    var qs: [$]\n    init(n: Int, qs: [$]) {\n        self.n = n\n"
         "        self.qs = qs.copy()\n    }\n%s}\n")
ADDRESS = {
    "local": ("", "    var a = made$()\n", "C(Ptr.of(a[0]), 2)"),
    "grown": ("", "    var a = made$()\n    for k in [3, 4, 5, 6, 7] { a.push($(k, k)) }\n", "C(Ptr.of(a[0]), 2)"),
    "field": ("", "    var h = @(1, made$())\n", "C(Ptr.of(h.qs[0]), 2)"),
    "global": ("var all$: [$, layout: soa] = [$(1, 10), $(2, 20)]\n", "", "C(Ptr.of(all$[0]), 2)"),
    "nested": ("", "    var a = [made$(), made$()]\n", "C(Ptr.of(a[1][0]), 2)"),
    "handle": ("", "    val h = shared @(1, made$())\n", "C(Ptr.of(h.qs[0]), 2)"),
    "list parameter": ("func go$(var a: [$]) -> Int { return C(Ptr.of(a[0]), 2) }\n", "    var a = made$()\n", "go$(a)"),
    "element parameter": (OWNER % "" + "func go$(var q: $) -> Int { return C(Ptr.of(q), 2) }\n",
                          "    var h = Own$(1, made$())\n", "go$(h.qs[0])"),
    "self": ("patch object $ {\n    func go() -> Int { return C(Ptr.of(self), 2) }\n}\n",
             "    var h = @(1, made$())\n", "h.qs[0].go()"),
    "field of self": (OWNER % "    func go() -> Int { return C(Ptr.of(self.qs[0]), 2) }\n",
                      "    var h = Own$(1, made$())\n", "h.go()"),
    "result": ("func at$(var h: @) -> *unchecked $ { return Ptr.of(h.qs[0]) }\n",
               "    var h = @(1, made$())\n    val p = at$(h)\n", "C(p, 2)"),
    "closure": ("", "    val f = func() -> Int {\n        var h = @(1, made$())\n        return C(Ptr.of(h.qs[0]), 2)\n    }\n", "f()"),
    "part": ("extern func addressField(p: *unchecked Int, n: Int) -> Int\n",
             "    var h = @(1, made$())\n", "addressField(Ptr.of(h.qs[0].x), 2)"),
    "offset": ("", "    var h = @(1, made$())\n    val p: *unchecked $ = Ptr.offset(Ptr.of(h.qs[0]), 1)\n", "p.x * 41 + p.z"),
    "void": ("extern func addressRun14(p: *unchecked Void, n: Int) -> Int\n",
             "    var h = @(1, made$())\n", "addressRun14(Ptr.cast[Void](Ptr.of(h.qs[0])), 2)"),
}


def addresses():
    """The program of the table, and what it prints. The last element type has
    no address taken of it, and keeps its columns."""
    types, body, says = "", "func main() {\n", ""
    for i, (name, (decl, before, asked)) in enumerate(ADDRESS.items()):
        text = (f"object $ {{\n    val x: Int\n    val z: Int\n}}\nobject @ {{\n    val n: Int\n    val qs: [$]\n}}\n"
                f"func made$() -> [$] {{\n    val qs: [$, layout: soa] = [$(1, 10), $(2, 20)]\n    return qs\n}}\n"
                + (f"extern func C(p: *unchecked $, n: Int) -> Int\n" if "C(" in decl + before + asked else "") +
                f"{decl}func run$() {{\n{before}    println(\"{name} {{{asked}}}\")\n}}\n")
        types += text.replace("C(", f"addressRun{i}(").replace("$", f"Q{i}").replace("@", f"Holder{i}")
        body += f"    runQ{i}()\n"
        says += f"{name} 102\n"
    return types + """object Kept {
    val x: Int
    val z: Int
}
""" + body + """    val kept: [Kept, layout: soa] = [Kept(1, 10), Kept(2, 20)]
    println("{kept[1].z}")
}
""", says + "20\n"


RAYLIB = """import raylib
func inside(p: Vector2, ps: [Vector2]) -> Bool { return p.inside_polygon(ps) }
func main() {
    val a: [Vector2, layout: soa] = [Vector2(0.0, 0.0), Vector2(10.0, 0.0), Vector2(10.0, 20.0), Vector2(0.0, 20.0)]
    println("{Vector2(5.0,2.0).inside_polygon(a)} {Vector2(9.0,1.0).inside_polygon(a)} {inside(Vector2(9.0,19.0), a)}")
    println("{Vector2(11.0,2.0).inside_polygon(a)} {a[1].inside_polygon(a.copy())} {a[2].y}")
    val ask = func(ps: [Vector2]) -> Bool { return Vector2(9.0,1.0).inside_polygon(ps) }
    println("{ask(a)} {ask([Vector2(0.0, 0.0), Vector2(1.0, 0.0), Vector2(0.0, 1.0)])}")
    val none: [Vector2, layout: soa] = []
    println("{Vector2(9.0,1.0).inside_polygon(none)}")
}
"""

LIBRARY = """-- A library that hands lists to C: the program keeps the list in columns,
-- or the library does.
pub object P {
    pub var x: Int
    pub var y: Float32
    pub var z: Int
    pub init(x: Int, y: Float32, z: Int) {
        self.x = x
        self.y = y
        self.z = z
    }
}
extern func rowSum(ps: [P]) -> Int
extern func rowBump(ps: [P])
pub func total(ps: [P]) -> Int { return rowSum(ps) }
pub func bump(ps: [P]) { rowBump(ps) }
pub func fresh() -> [P] {
    val ps: [P, layout: soa] = [P(1, Float32(1.5), 10), P(2, Float32(2.5), 20)]
    return ps
}
"""
LIBRARY_USER = """extern func rowNamed(name: String, ps: [P], twice: Bool, add: Float32) -> Int
func main() {
    val mine: [P, layout: soa] = [P(1, Float32(1.5), 10), P(2, Float32(2.5), 20)]
    println("{total(mine)} {total(fresh())} {rowNamed("ab", fresh(), false, Float32(0.0))}")
    bump(mine)
    println("{total(mine)} {mine[0].x} {mine[1].x}")
}
"""

ROWS_MODULE = """
object Rows {}
object RowsOwner {
    val name: String
    val vs: [Vector2]
}
nocopy object RowsFile {
    var id: Float32
    val vs: [Vector2]
    init(id: Float32, vs: [Vector2]) {
        self.id = id
        self.vs = vs.copy()
    }
}
patch object Rows {
    static func bump(var vs: [Vector2]) {}
    static func grow(var vs: [Vector2], n: Int) {}
    static func shrink(var vs: [Vector2], n: Int) {}
    static func replace(var vs: [Vector2]) {}
    static func nested(var vs: [[Vector2]]) {}
    static func owner(var o: RowsOwner) {}
    static func one(var v: Vector2) {}
    static func lent(f: RowsFile) -> Float32 {}
}
"""
VAR = """-- The natives of a standard library module, which may take a list as `var`
-- and an element by its address (the module `Rows`, native_rows.py).
import raylib
func show(vs: [Vector2]) {
    for v in vs { print("{v.x},{v.y} ") }
    println("{vs.len()}")
}
func through(var v: Vector2) {
    Rows.one(v)
    println("in the callee {v.x}")
}
func renamed(var f: RowsFile) {
    f.id = Float32(50.0)
    println("lent on {Rows.lent(f)}")
}
func main() {
    var a: [Vector2, layout: soa] = [Vector2(0.0, 1.0), Vector2(10.0, 2.0), Vector2(10.0, 20.0)]
    Rows.bump(a)
    show(a)
    Rows.grow(a, 20)
    show(a)
    Rows.shrink(a, 2)
    show(a)
    a.push(Vector2(5.0, 5.0))
    show(a)
    Rows.one(a[1])
    show(a)
    through(a[1])
    show(a)
    var files: [RowsFile, layout: soa] = [RowsFile(Float32(1.0), a), RowsFile(Float32(2.0), a)]
    println("lent {Rows.lent(files[1])} {Rows.lent(RowsFile(Float32(3.0), a))}")
    renamed(files[1])
    println("lent {Rows.lent(files[1])}")
    Rows.shrink(a, 0)
    show(a)
    Rows.grow(a, 3)
    show(a)
    Rows.replace(a)
    a.push(Vector2(5.0, 5.0))
    show(a)
    var e: [Vector2, layout: soa] = []
    Rows.grow(e, 9)
    show(e)
    var nested: [[Vector2]] = [a.copy(), e.copy()]
    Rows.nested(nested)
    for vs in nested { show(vs) }
    nested[2].push(Vector2(1.0, 1.0))
    show(nested[2])
    var owner = RowsOwner("owner", a.copy())
    Rows.owner(owner)
    show(owner.vs)
    var owners: [RowsOwner, layout: soa] = [RowsOwner("owner", a.copy())]
    Rows.owner(owners[0])
    show(owners[0].vs)
}
"""
HELD = """-- The C makes a list longer while an operation reads one of its elements:
-- the columns would move under it, so the program stops, as `push` does.
import raylib
var held: [Vector2, layout: soa] = [Vector2(1.0, 2.0), Vector2(3.0, 4.0)]
func grow(var v: Vector2) {
    Rows.grow(held, 20)
    println("{v.x}")
}
func main() {
    grow(held[0])
    println("not reached")
}
"""

# A type that a library and its program share, where one of them gives C a
# list of it behind a pointer and the other one keeps the list in columns.
SHARED = """-- A library that hands C a list of its object behind a pointer.
pub object Q {
    pub val x: Int
    pub val z: Int
}
pub object Holder {
    pub val id: Int
    pub val qs: [Q]
}
pub object Own {
    pub val x: Int
    pub val z: Int
}
pub object OwnHolder {
    pub val id: Int
    pub val qs: [Own]
}
extern func behindPointer(h: *unchecked Holder) -> Int
pub func ask(h: Holder) -> Int {
    val mine = Holder(h.id, h.qs.copy())
    return behindPointer(Ptr.of(mine))
}
val kept: [Own, layout: soa] = [Own(1, 10), Own(2, 20)]
pub func fresh() -> [Own] {
    val all: [Own, layout: soa] = [Own(1, 10), Own(2, 20)]
    return all
}
pub func early() -> [Own] { return kept.copy() }
pub object Step {
    pub val x: Int
    pub val z: Int
}
pub func next(var s: Step) -> Int {
    val q: *unchecked Step = Ptr.offset(Ptr.of(s), 1)
    return q.x
}
"""
SHARED_USER = """extern func behindHandle(h: shared OwnHolder) -> Int
var steps: [Step, layout: soa] = [Step(1, 10), Step(2, 20)]
func main() {
    val qs: [Q, layout: soa] = [Q(1, 10), Q(2, 20)]
    println("library {ask(Holder(1, qs.copy()))} {qs[1].z}")
    println("program {behindHandle(shared OwnHolder(1, fresh()))}")
    println("early {behindHandle(shared OwnHolder(1, early()))}")
    println("next {next(steps[0])}")
}
"""

# What the program of the issue prints, so that two wrong builds do not pass.
RAYLIB_SAYS = "true true true\nfalse false 20\ntrue false\nfalse\n"


def sh(cmd, cwd, env=None, timeout=240):
    p = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def main():
    ironc, iron, root = (Path(a).resolve() for a in sys.argv[1:4])
    env = dict(os.environ, IRON_OFFLINE="1", PATH=f"{ironc.parent}{os.pathsep}{os.environ['PATH']}")
    grind = shutil.which("valgrind")
    work = Path(tempfile.mkdtemp(prefix="iron-native-rows-"))
    try:
        rc, tc = sh([ironc, "toolchain", "path"], work, env)
        clang = Path(tc.strip()) / "bin" / "clang"
        rc, out = sh([clang, "-O1", "-g", "-Wall", "-Werror", "-I", root / "src", "-c",
                      Path(__file__).resolve().parent / "native_rows/native.c", "-o", "native.o"], work)
        if rc:
            sys.exit("FAIL: native.c does not compile\n" + out)
        rc, out = sh([clang.parent / "llvm-ar", "rcs", "libnative.a", "native.o"], work)
        if rc:
            sys.exit("FAIL: no archive of native.c\n" + out)

        # The standard library with the module `Rows` in it.
        own = work / "src"
        shutil.copytree(root / "src", own, ignore=shutil.ignore_patterns("lsp", "analyzer", "lir", "hir", "ml"))
        with open(own / "stdlib/raylib.iron", "a", encoding="utf-8") as f:
            f.write(ROWS_MODULE)
        rows_env = dict(env, IRON_LIB_DIR=str(own))

        def run(name, text, env=env, flags=()):
            here = work / name
            here.mkdir()
            (here / "p.iron").write_text(text, encoding="utf-8")
            source = ["--packed-source", "p.iron"] if text.startswith("-- @file") else ["p.iron"]
            rc, out = sh([ironc, "build", "--borrow-check=off", *source, "-o", "p", *flags, f"-L{work}", "-lnative"], here, env)
            if rc:
                return -1, "does not build\n" + out[:3000]
            return sh([here / "p"], here, env, 60)

        def twins(name, text, env=env, flags=(), says=None):
            columns, rows = run(name, text, env, flags), run(name + "-rows", text.replace(SOA, ""), env, flags)
            if rows[0] or (says is not None and rows[1] != says):
                return f"{name}: the lists in rows: {rows[0]} {rows[1]}"
            if columns != rows:
                return f"{name}: in columns\n{columns[0]} {columns[1]}\nin rows\n{rows[1]}"
            if grind:
                rc, out = sh([grind, "-q", "--error-exitcode=99", "--leak-check=full",
                              "--errors-for-leak-kinds=definite", work / name / "p"], work)
                if rc:
                    return f"{name}: valgrind: {out[:3000]}"
            return None

        def in_rows(name, made_program, kept):
            text, says = made_program()
            failed = twins(name, text, says=says) or twins(name + "-release", text, flags=("--release",), says=says)
            if failed:
                return failed
            # Only the element type `kept` has columns.
            rc, out = sh([ironc, "build", "--borrow-check=off", "--emit-c", "p.iron"], work / name, env)
            made = [c for f in (work / name).rglob("p.c") for c in re.findall(r"(\w+)_create_soa\(void\)", f.read_text())]
            return None if made == [f"Iron_List_Iron_{kept}"] else f"{name}: lists in columns: {made} {out[:500] if rc else ''}"

        def library(name, text, source=LIBRARY):
            lib = work / f"{name}-lib"
            (lib / "src").mkdir(parents=True)
            (lib / "iron.toml").write_text('[package]\nname = "sums"\nversion = "0.1.0"\ntype = "lib"\n')
            (lib / "src/lib.iron").write_text(source)
            rc, out = sh([iron, "build", "--borrow-check=off"], lib, env)
            if rc:
                return f"{name}: the library does not build\n{out[:3000]}"
            stub = (lib / "target/sums.iron-stub").read_text().rstrip("\n") + "\n"
            packed = '-- @file: "sums.iron-stub" @line: 1 @lines: %d\n%s-- @file: "app.iron" @line: 1\n%s' \
                % (stub.count("\n"), stub, text)
            got = run(name, packed, env, (f"-L{lib / 'target'}", "-lsums"))
            want = run(name + "-rows", (source + "\n" + text).replace(SOA, ""))
            return None if got == want and not want[0] else f"{name}: {got}\nas one program, in rows: {want}"

        def held():
            rc, out = run("held", HELD, rows_env)
            stopped = rc and "iron: list changed while a pointer to one of its elements is in use" in out
            return None if stopped else f"held: the program was not stopped: {rc} {out}"

        jobs = [
            lambda: twins("extern", EXTERN),
            lambda: twins("extern-release", EXTERN, flags=("--release",)),
            lambda: twins("raylib", RAYLIB, says=RAYLIB_SAYS),
            lambda: library("library", LIBRARY_USER),
            lambda: library("library-columns", LIBRARY_USER.replace("val mine: [P, layout: soa]", "val mine: [P]")),
            lambda: library("shared", SHARED_USER, SHARED),
            lambda: in_rows("behind", behind, "P"),
            lambda: in_rows("address", addresses, "Kept"),
            lambda: twins("var", VAR, rows_env),
            held,
        ]
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            failed = [r for r in pool.map(lambda job: job(), jobs) if r]
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for r in failed:
        print("FAIL " + r)
    if failed:
        sys.exit(1)
    print("native_rows OK (%d programs%s)" % (len(jobs), "" if grind else ", no valgrind"))


if __name__ == "__main__":
    main()
