"""The body of a reflection loop is the code of the file it is written in
(manual 5.10 and 8.1, #1539).

`comptime for f in fields(T)` is expanded by cloning its body once per
field, and every node of a clone carries the span of the field, which may
be declared in another file than the loop. What a file may use of another
file is decided by where the code is written: each use below is checked
outside a loop and inside one, and the two must agree. Only `value.(f)`
reaches a private field, and only an interface default copied into an
implementor is generated code.

Usage: reflection_visibility.py IRON_BIN"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

IRON = Path(sys.argv[1]).resolve()
ENV = dict(os.environ, IRON_OFFLINE="1")
MANIFEST = '[package]\nname = "pkg"\nversion = "0.1.0"\ntype = "bin"\n'
ERROR = re.compile(r"^error\[(E\d+)\]: (.*)$", re.M)
SUFFIX = ": a reflection loop of this function uses it"

OTHER = """pub object Rec {
    pub val id: Int
    val hid: Int
    pub init(id: Int) {
        self.id = id
        self.hid = 7
    }
    init named_priv() {
        self.id = 0
        self.hid = 0
    }
    func priv_m() -> Int { return 1 }
    pub func pub_m() -> Int { return 2 }
}
func secret() -> Int { return 42 }
pub func open() -> Int { return 1 }
object Hidden { val n: Int }
pub object Open {
    pub val a: Int
    val b: Int
}
val SECRET_G = 5
pub val OPEN_G = 6
interface HidI { func m() -> Int }
pub object PInit {
    pub val x: Int
    init(x: Int) { self.x = x }
}
enum HidE { A, B(Int) }
pub enum OpenE { P, Q(Int) }
pub func hid_e() -> HidE { return HidE.A }
pub func hid_b() -> HidE { return HidE.B(1) }
object HidS {
    val n: Int
    pub static func Make() -> Int { return 1 }
}
"""

# One statement per kind of use: (statement, the E0320 messages it gets
# from src/main.iron, without the note of a reflection loop).
PRIVATE = "is private to src/other.iron and not visible from src/main.iron"
def symbol(name):
    return f"private symbol '{name}' (declared in src/other.iron) is not visible from src/main.iron"

ENUM = f"enum 'HidE' {PRIVATE}"
USES = {
    "function": ("n += secret()", [symbol("secret")]),
    "object and its field": ("n += Hidden(1).n",
                             [symbol("Hidden"), f"field 'n' of 'Hidden' {PRIVATE}"]),
    "global": ("n += SECRET_G", [symbol("SECRET_G")]),
    "interface in an annotation": ("val i: HidI? = null", [f"interface 'HidI' {PRIVATE}"]),
    "interface in a list annotation": ("val l: [HidI] = []", [f"interface 'HidI' {PRIVATE}"]),
    "field": ("n += r.hid", [f"field 'hid' of 'Rec' {PRIVATE}"]),
    "method": ("n += r.priv_m()", [f"method 'Rec.priv_m' {PRIVATE}"]),
    "field-wise constructor": (
        "val o = Open(1, 2)",
        [f"field 'b' of 'Open' (set by its field-wise constructor) {PRIVATE}"]),
    "init": ("val p = PInit(1)", [f"init of 'PInit' {PRIVATE}"]),
    "named init": ("val q = Rec.named_priv()", [f"init 'Rec.named_priv' {PRIVATE}"]),
    "function in a lambda": ("val g = func() -> Int { return secret() }", [symbol("secret")]),
    "method in a lambda": ("val g = func() -> Int { return r.priv_m() }",
                           [f"method 'Rec.priv_m' {PRIVATE}"]),
    "function in a nested block": ("if n == 0 { n += secret() }", [symbol("secret")]),
    # `Type.Name(...)` is parsed as an enum construction (#1707).
    "object through an uppercase static call": ("n += HidS.Make()", [symbol("HidS")]),
    "enum unit variant": ("val e = HidE.A", [ENUM]),
    "enum payload variant": ("val e = HidE.B(1)", [ENUM]),
    "enum qualified arm": ("match hid_e() { HidE.A -> { n += 1 }\n else -> { } }", [ENUM]),
    "enum bare payload arm": ("match hid_b() { B(x) -> { n += x }\n else -> { } }", [ENUM]),
    "enum bare unit arm": ("match hid_e() { A -> { n += 1 }\n else -> { } }", [ENUM]),
    # What the file may use. `MineE.A` shares its name with `HidE.A` (#1705).
    "own private enum": ("match MineE.A { A -> { n += 1 }\n C(x) -> { n += x } }", []),
    "pub enum": ("match OpenE.Q(2) { OpenE.P -> { }\n Q(x) -> { n += x } }", []),
    "own private function": ("n += mine()", []),
    "own private object": ("n += Mine(1).v", []),
    "own private object, uppercase static call": ("n += Mine.Make()", []),
    "pub function": ("n += open()", []),
    "pub global": ("n += OPEN_G", []),
    "pub method": ("n += r.pub_m()", []),
    "pub field": ("n += r.id", []),
}

MAIN = """import other
func mine() -> Int {{ return 3 }}
object Mine {{
    val v: Int
    static func Make() -> Int {{ return 1 }}
}}
enum MineE {{ A, C(Int) }}
func main() {{
    var n = 0
    var r = Rec(1)
{body}
    println("{{n}}")
}}
"""

failures = []


def check(files, command="check", lines=False):
    """The (code, message) of each error and the files the errors point at
    (with the line, `file:line`, when `lines`)."""
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        (root / "src").mkdir()
        (root / "iron.toml").write_text(MANIFEST)
        for name, text in files.items():
            (root / "src" / name).write_text(text)
        p = subprocess.run([str(IRON), command], cwd=root, capture_output=True, text=True,
                           env=ENV, timeout=300)
        out = p.stdout + p.stderr
        at = re.findall(r"^\s*--> (\S+?:\d+):\d+" if lines else r"^\s*--> (\S+?):\d+:\d+",
                        out, re.M)
        return p.returncode, ERROR.findall(out), at, p.stdout


def expect(name, got, want):
    if got != want:
        failures.append(f"{name}:\n  expected {want}\n  got      {got}")


def e0320(errors):
    return sorted(m for code, m in errors if code == "E0320")


def others(errors):
    return sorted((code, m) for code, m in errors if code != "E0320")


def loop(statement, over="Rec"):
    return f"    comptime for f in fields({over}) {{\n        {statement}\n    }}"


def matrix():
    for name, (statement, want) in USES.items():
        rc, errors, _, out = check({"other.iron": OTHER,
                                    "main.iron": MAIN.format(body="    " + statement)})
        expect(f"{name}, outside a loop", e0320(errors), sorted(want))
        expect(f"{name}, outside a loop: other errors", others(errors), [])
        for form, body in {
            "in a loop": loop(statement),
            # The loop's own type is declared in the file of the loop: the
            # spans of the clones are of this file, as outside a loop.
            "in a loop over a type of the same file": loop(statement, "Mine"),
            "in a comptime if of a loop": loop("comptime if f.is_pub { %s }" % statement),
            "in a comptime match of a loop":
                loop("comptime match f.type { Int -> { %s } else -> { } }" % statement),
            "in a nested loop":
                loop("comptime for g in fields(Open) { comptime if g.is_pub { %s } }" % statement),
        }.items():
            rc2, errors2, at, out2 = check({"other.iron": OTHER,
                                            "main.iron": MAIN.format(body=body)})
            got = sorted(set(m.removesuffix(SUFFIX) for m in e0320(errors2)))
            expect(f"{name}, {form}", got, sorted(want))
            expect(f"{name}, {form}: other errors", others(errors2), [])
            expect(f"{name}, {form}: exit status", rc2 != 0, bool(want))
            if want and form != "in a loop over a type of the same file":
                expect(f"{name}, {form}: reported in the file of the loop",
                       [a for a in at if not a.startswith("src/main.iron")], [])


def reflective_access():
    # `r.(f)` reads the private field of the reflected object (manual 8.1).
    body = loop('n += r.(f)')
    rc, errors, _, out = check({"other.iron": OTHER, "main.iron": MAIN.format(body=body)},
                               "run")
    expect("r.(f) on a private field", errors, [])
    expect("r.(f) on a private field: output", out.strip().splitlines()[-1:], ["8"])


def generated_forms():
    # A loop of a program is not generated code: `T.__fields` stays E0356.
    for name, body in {"outside a loop": "    val z = Open.__fields(1, 2)",
                       "in a loop": loop("val z = Open.__fields(1, 2)")}.items():
        rc, errors, _, _ = check({"other.iron": OTHER, "main.iron": MAIN.format(body=body)})
        expect(f"__fields {name}", sorted(set(code for code, _ in errors)), ["E0356"])
    # A `val` field of a local is written through `x.(f)` only.
    main = """object P {
    val a: Int
    val b: Int
    func copy_of(o: P) -> P {
        var out = P(0, 0)
        comptime for f in fields(P) {
            %s
        }
        return out
    }
}
func main() {
    val p = P(1, 2).copy_of(P(3, 4))
    println("{p.a} {p.b}")
}
"""
    rc, errors, _, out = check({"main.iron": main % "out.(f) = o.(f)"}, "run")
    expect("x.(f) writes a val field of a local of the method's type", errors, [])
    expect("x.(f) write: output", out.strip().splitlines()[-1:], ["3 4"])
    rc, errors, _, _ = check({"main.iron": main % "out.a = o.a"})
    expect("a val field written by name in a loop", rc != 0, True)
    rc0, errors0, _, _ = check({"main.iron": main.replace(
        "        comptime for f in fields(P) {\n            %s\n        }\n",
        "        out.a = o.a\n")})
    expect("a val field written by name: same errors in a loop",
           sorted(set(errors)), sorted(set(errors0)))


def generic_function():
    # An instance of a generic function is the code of the file of the
    # function, whatever the file of the type it reflects.
    lib = """func lib_secret() -> Int { return 5 }
pub func total[T](x: T) -> Int {
    var n = 0
    comptime for f in fields(T) {
        %s
    }
    return n
}
"""
    main = """import lib
func main_secret() -> Int { return 9 }
pub object Pair {
    pub val a: Int
    pub val b: Int
}
func main() {
    println("{total(Pair(1, 2))}")
}
"""
    rc, errors, _, out = check({"lib.iron": lib % "n += x.(f) + lib_secret()", "main.iron": main},
                               "run")
    expect("generic: a private function of the function's file", errors, [])
    expect("generic: output", out.strip().splitlines()[-1:], ["13"])
    rc, errors, at, _ = check({"lib.iron": lib % "n += main_secret()", "main.iron": main})
    expect("generic: a private function of the reflected type's file",
           sorted(set(m.removesuffix(SUFFIX) for m in e0320(errors))),
           ["private symbol 'main_secret' (declared in src/main.iron) is not visible from "
            "src/lib.iron"])
    expect("generic: reported in the file of the function",
           [a for a in at if not a.startswith("src/lib.iron")], [])
    # The same for `Type.Name(...)` and `Type.name(...)` of a private
    # object of the function's file (#1707).
    lib2 = """object Mine2 {
    val n: Int
    static func Make() -> Int { return 1 }
    static func make() -> Int { return 2 }
}
pub func walk[T](x: T) -> Int {
    var n = 0
    comptime for f in fields(T) {
        n += Mine2.Make() + Mine2.make()
    }
    return n
}
"""
    main2 = """import lib
pub object M2 {
    pub val a: Int
    pub val b: Int
}
func main() {
    println("{walk(M2(1, 2))}")
}
"""
    rc, errors, _, out = check({"lib.iron": lib2, "main.iron": main2}, "run")
    expect("generic: an uppercase static call of the function's file", errors, [])
    expect("generic: uppercase static call: output", out.strip().splitlines()[-1:], ["6"])


def interface_default():
    # A default body is written in the file of the interface. Copied into
    # an implementor of another file it reads the implementor's private
    # fields through `self.(f)` and builds it with Fields[Self], and it is
    # still that file's code for every name written in it.
    lib = """func lib_secret() -> Int { return 5 }
pub interface Sum {
    readonly func sum() -> Int {
        var n = 0
        comptime for f in fields(Self) {
            comptime match f.type {
                Int -> { n += self.(f) }
                else -> { }
            }
            %s
        }
        return n
    }
    static func zero() -> Self {
        var b = Fields[Self]()
        comptime for f in fields(Self) {
            comptime match f.type {
                Int -> { b.(f) = 0 }
                else -> { }
            }
        }
        return b.build()
    }
}
"""
    main = """import lib
func main_secret() -> Int { return 9 }
object Inner { val k: Int }
pub object Row impl Sum {
    val a: Int
    val b: Int
    val inner: Inner
}
func main() {
    println("{Row(1, 2, Inner(3)).sum()} {Row.zero().inner.k}")
}
"""
    rc, errors, _, out = check({"lib.iron": lib % "n += lib_secret()", "main.iron": main}, "run")
    expect("default: a private function of the interface's file", errors, [])
    expect("default: output", out.strip().splitlines()[-1:], ["18 0"])
    rc, errors, at, _ = check({"lib.iron": lib % "n += main_secret()", "main.iron": main})
    expect("default: a private function of the implementor's file",
           sorted(set(m.removesuffix(SUFFIX) for m in e0320(errors))),
           ["private symbol 'main_secret' (declared in src/main.iron) is not visible from "
            "src/lib.iron"])
    expect("default: reported in the file of the interface",
           [a for a in at if not a.startswith("src/lib.iron")], [])

# A generic function anywhere in the program makes the analysis run a
# second round of resolve and type check, which sees the names the first
# round wrote; every program that is accepted must be checked with it.
GENERIC = """func ident[T](x: T) -> T { return x }
"""
ZERO = """pub interface Zero {
    static func zero() -> Self {
        var b = Fields[Self]()
        comptime for f in fields(Self) {
            comptime match f.type {
                Int -> { b.(f) = 0 }
                else -> { }
            }
        }
        return b.build()
    }
}
"""
MK = """pub interface Mk {
    static func twice() -> Int {
%s
    }
    readonly func v() -> Int
}
"""
MK_SELF = """        val a = Self.make()
        val b = Self()
        return a.v() + b.v()"""
MK_ROW = """object Row impl Mk {
    var a: Int
    init() { self.a = 5 }
    init make() { self.a = 7 }
    readonly func v() -> Int { return self.a }
}
func main() {
    println("{Row.twice()}%s")
}
"""
def row_symbol(use="src/lib.iron"):
    return f"private symbol 'Row' (declared in src/main.iron) is not visible from {use}"


def default_private_implementor():
    # A default copied into a private implementor of another file stands
    # for it with `Self` (#1594): Fields[Self]() becomes Row.__fields(...)
    # or Row(), and the type checker writes Row for `Self` in Self() and
    # Self.make(). Neither is a use of Row by the interface's file. Row
    # written by that file still is.
    fields_row = """import lib
object Row impl Zero {
    val a: Int
    val b: Int
}
func main() {
    println("{Row.zero().a}%s")
}
"""
    for generic, call in (("", ""), (GENERIC, "{ident(1)}")):
        tag = " (with a generic)" if generic else ""
        rc, errors, _, out = check({"lib.iron": ZERO, "main.iron": generic + fields_row % call}, "run")
        expect("#1594: Fields[Self] of a private implementor" + tag, (rc, errors), (0, []))
        expect("#1594: output" + tag, out.strip().splitlines()[-1:], ["0" + ("1" if generic else "")])
    # A zero-argument init: Fields[Self]() becomes Row().
    zero_init = """import lib
object Row impl Zero {
    var a: Int
    var b: Int
    init() {
        self.a = 5
        self.b = 6
    }
}
func main() {
    println("{Row.zero().a}{ident(1)}")
}
"""
    rc, errors, _, out = check({"lib.iron": ZERO, "main.iron": GENERIC + zero_init}, "run")
    expect("#1594: Fields[Self] through a zero-argument init", (rc, errors), (0, []))
    expect("#1594: zero-argument init output", out.strip().splitlines()[-1:], ["01"])
    two = ZERO.replace("""        var b = Fields[Self]()
""", """        var b = Fields[Self]()
        var c = Fields[Self]()
""").replace("Int -> { b.(f) = 0 }", "Int -> {\n                    b.(f) = 0\n                    c.(f) = 1\n                }").replace(
        "return b.build()", "val x = c.build()\n        return b.build()")
    rc, errors, _, out = check({"lib.iron": two, "main.iron": GENERIC + fields_row % "{ident(1)}"}, "run")
    expect("#1594: two builders in one default", (rc, errors), (0, []))
    expect("#1594: two builders output", out.strip().splitlines()[-1:], ["01"])

    # Self() and Self.make() in a default, directly and in a lambda.
    in_lambda = """        val g = func() -> Int { return Self.make().v() + Self().v() }
        return g()"""
    for body, where in ((MK_SELF, ""), (in_lambda, " in a lambda")):
        for generic, call in (("", ""), (GENERIC, "{ident(1)}")):
            tag = where + (" (with a generic)" if generic else "")
            rc, errors, _, out = check({"lib.iron": MK % body,
                                        "main.iron": "import lib\n" + generic + MK_ROW % call}, "run")
            expect("#1594: Self in a default of a private implementor" + tag, (rc, errors), (0, []))
            expect("#1594: Self output" + tag, out.strip().splitlines()[-1:],
                   ["12" + ("1" if generic else "")])

    # Row written by the interface's file is its use of Row.
    written = """        val a = Row.make()
        val b = Row()
        return a.v() + b.v()"""
    for generic, call in (("", ""), (GENERIC, "{ident(1)}")):
        tag = " (with a generic)" if generic else ""
        rc, errors, at, _ = check({"lib.iron": MK % written,
                                   "main.iron": "import lib\n" + generic + MK_ROW % call}, lines=True)
        expect("#1594: Row written in a default" + tag, e0320(errors), [row_symbol()] * 2)
        expect("#1594: Row written in a default: where" + tag, sorted(set(at)),
               ["src/lib.iron:3", "src/lib.iron:4"])
    mixed = """        val a = Self.make()
        val b = Row()
        return a.v() + b.v()"""
    rc, errors, at, _ = check({"lib.iron": MK % mixed,
                               "main.iron": "import lib\n" + GENERIC + MK_ROW % "{ident(1)}"}, lines=True)
    expect("#1594: Self and Row in one default", (e0320(errors), at),
           ([row_symbol()], ["src/lib.iron:4"]))

    # Fields[Row] outside a default stays an error, and Row stays a use.
    lib = """pub func mk() -> Int {
    var b = Fields[Row]()
    return 1
}
"""
    main = """import lib
object Row {
    val a: Int
}
func main() {
    println("{mk()}")
}
"""
    rc, errors, at, _ = check({"lib.iron": lib, "main.iron": main})
    expect("#1594: Fields[Row] in a function of another file",
           (e0320(errors), [c for c, _ in others(errors)]), ([row_symbol()], ["E0357"]))
    # A field of the implementor is judged where it is declared.
    third = """object Hid { val n: Int }
"""
    main = """import lib
import third
object Row impl Zero {
    val a: Int
    val h: Hid
}
func main() {
    println("{Row.zero().a}")
}
"""
    rc, errors, at, _ = check({"lib.iron": ZERO, "third.iron": third, "main.iron": main})
    expect("#1594: a private field type of a third file",
           (sorted(set(e0320(errors))), sorted(set(at))),
           (["object 'Hid' is private to src/third.iron and not visible from src/main.iron",
             "private symbol 'Hid' (declared in src/third.iron) is not visible from src/main.iron"],
            ["src/main.iron"]))
    # The header names Row. The Self in the patch still denotes it
    # after a generic triggers another resolve round (#1595).
    lib = """patch object Row {
    pub static func again() -> Int { return Self.seven() }
}
"""
    main = "import lib\n" + GENERIC + """object Row {
    val a: Int
    pub static func seven() -> Int { return 7 }
}
func main() {
    println("{Row.again()}{ident(1)}")
}
"""
    rc, errors, at, _ = check({"lib.iron": lib, "main.iron": main}, lines=True)
    expect("#1595: patch header in another file",
           (e0320(errors), at), (["object 'Row' is private to src/main.iron and not visible from src/lib.iron"], ["src/lib.iron:1"]))


def written_types():
    # A use in a type is checked where the name was written, before
    # substituting the type arguments of a caller (#1595).
    other = OTHER + """
pub func make() -> Hidden { return Hidden(4) }
pub func keep[T](x: T) -> T { return x }
pub object Container[T] { pub val x: T }
"""
    hidden = "object 'Hidden' " + PRIVATE
    for top, stmt, want in [
        ("", "val h: Hidden = make()", [hidden]),
        ("", "val xs: [Hidden] = []", [hidden]),
        ("", "val h: Map[String, Hidden] = Map[String, Hidden]()", [hidden] * 2),
        ("", "val xs: [[Hidden]] = []", [hidden]),
        ("", "val h: ?*Hidden = null", [hidden]),
        ("", "val h = make()  if h is Hidden { println(1) }", [hidden]),
        ("", "val r = Rec(3)  if r is HidI { println(1) }", ["interface 'HidI' " + PRIVATE]),
        ("func f(x: Hidden) -> Hidden { return x }", "", [hidden] * 2),
        ("func f(x: (Int, Hidden)) {}", "", [hidden]),
        ("func f(x: shared Hidden) {}", "", [hidden]),
        ("object O { val f: func(Hidden) -> Hidden }", "", [hidden] * 2),
        ("object O { val h: Hidden }", "", [hidden]),
        ("enum E { V(Hidden) }", "", [hidden]),
        ("interface I { func f(x: Hidden) }", "", [hidden]),
        ("func f[T](x: Hidden, y: T) {}", "", [hidden]),
        ("func f[Hidden](x: Hidden) -> Hidden { return x }", 'println("{f(3)}")', []),
        ("", "val x = keep(make())  val y = Container(x)", []),
    ]:
        main = "import other\n" + top + "\nfunc main() { " + stmt + " }\n"
        rc, errors, _, _ = check({"other.iron": other, "main.iron": main})
        expect(top + stmt, e0320(errors), sorted(want))
        if not want:
            expect(top + stmt + " accepted", (rc, errors), (0, []))

    # The resolver rejects the declaration. The other file still names
    # the built-in type, including when it has no symbol (#1729).
    for decl, annotation in [
        ("object Simd { val n: Int }", "Simd[UInt8, 16]"),
        ("enum Mask { A }", "Mask[UInt8, 16]"),
        ("interface View { func f() }", "View[Int]"),
        ("object Int { val n: Bool }", "Int"),
    ]:
        main = f"func read(x: {annotation}) {{}}\nfunc main() {{}}\n"
        rc, errors, _, _ = check({"other.iron": decl + "\n", "main.iron": main})
        expect(decl, (rc, [code for code, _ in errors]), (1, ["E0201"]))


def default_members():
    # Defaults keep their own implementor, even after specialization
    # (#1706 and #1708). Other objects have ordinary visibility.
    lib = """pub interface Mk {
    readonly func twice() -> Int {
        val a = Self.make()
        val b = Self()
        return a.v() + b.v()
    }
    readonly func v() -> Int
}
"""
    main = """import lib
pub object Bx[T] impl Mk {
    var a: Int
    var t: T?
    init() {
        self.a = 5
        self.t = null
    }
    init make() {
        self.a = 7
        self.t = null
    }
    readonly func v() -> Int { return self.a }
}
func main() {
    println("{Bx[Int]().twice()}")
}
"""
    rc, errors, _, out = check({"main.iron": main, "lib.iron": lib}, "run")
    expect("generic default inits", (rc, errors, out.strip().splitlines()[-1:]), (0, [], ["12"]))
    for generic in (False, True):
        param = "[T]" if generic else ""
        arg = "[Int]" if generic else ""
        src = """import other
import lib
pub object Row%s impl Peek { val a: Int }
func main() { println("{Row%s(2).peek()}") }
""" % (param, arg)
        lib = """pub interface Peek {
    readonly func peek() -> Int {
        val i: HidI? = null
        val r = Rec.named_priv()
        return r.priv_m() + r.hid + self.a
    }
}
"""
        rc, errors, _, _ = check({"other.iron": OTHER, "lib.iron": lib, "main.iron": src})
        wanted = ["interface 'HidI'", "init 'Rec.named_priv'", "method 'Rec.priv_m'",
                  "field 'hid' of 'Rec'"]
        expect("default members " + arg, e0320(errors),
               sorted(m + " " + PRIVATE.replace("main.iron", "lib.iron") for m in wanted))
    case = """import other
interface Sum {
    func sum() -> Int {
        val r = Rec(1)
        var n = 0
        comptime for f in fields(Rec) { n += r.(f) }
        return n
    }
}
object X impl Sum { val a: Int }
func main() { println("{X(1).sum()}") }
"""
    rc, errors, _, out = check({"main.iron": case, "other.iron": OTHER}, "run")
    expect("default reflection", (rc, errors, out.strip().splitlines()[-1:]), (0, [], ["8"]))


def issue_program():
    other = """pub object Rec {
    pub val id: Int
}
func secret() -> Int { return 42 }
object Hidden { val n: Int }
"""
    main = """func main() {
    var n = 0
    comptime for f in fields(Rec) {
        n += secret()
        n += Hidden(1).n
    }
    println("{n}")
}
"""
    rc, errors, at, _ = check({"other.iron": other, "main.iron": main}, "run")
    expect("the program of #1539", sorted(m.removesuffix(SUFFIX) for m in e0320(errors)),
           sorted([symbol("secret"), symbol("Hidden"), f"field 'n' of 'Hidden' {PRIVATE}"]))
    expect("the program of #1539: exit status", rc != 0, True)


def issue_1707():
    # A loop in other.iron over a type of main.iron calls other.iron's own
    # private object through `Type.Name(...)`.
    other = """object Mine2 {
    val n: Int
    static func Make() -> Int { return 1 }
}
pub func walk() -> Int {
    var n = 0
    comptime for f in fields(M) {
        n += Mine2.Make()
    }
    return n
}
"""
    main = """pub object M { pub val a: Int }
func main() { println("{walk()}") }
"""
    rc, errors, _, out = check({"other.iron": other, "main.iron": main}, "run")
    expect("the second program of #1707", errors, [])
    expect("the second program of #1707: output", out.strip().splitlines()[-1:], ["1"])


matrix()
issue_1707()
reflective_access()
generated_forms()
generic_function()
interface_default()
default_private_implementor()
written_types()
default_members()
issue_program()
if failures:
    print("\n".join(failures))
    print(f"FAIL: {len(failures)}")
    sys.exit(1)
print("PASS")
