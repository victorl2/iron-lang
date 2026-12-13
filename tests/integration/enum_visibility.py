"""An enum without `pub` is private to the file that declares it, and its
variants with it (manual 5.10, #1593).

An enum is named by a construction (`E.V`, `E.V(x)`, `E.v`, `E.v(x)`) or a
match arm (`E.V`, `E.V(x)`, `V(x)`, `V`); none of them is an identifier, and
for an unqualified arm only the subject says which enum is meant. Each use
below is written in src/main.iron and names an enum of src/other.iron.
A bare arm naming a variant of the subject's own enum is not a use of
another enum of the same variant name (#1705).

Usage: enum_visibility.py IRON_BIN"""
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

OTHER = """enum Colour { Red, Green }
enum Shape { Circle(Int), Square(Int) }
enum Mode { fast, slow(Int), Big }
enum Opt[T] { Some(T), None }
enum Wrap { W(Shape), N }
pub enum PubE { A, B(Int) }
pub func pmk() -> Colour { return Colour.Red }
pub func pshape() -> Shape { return Shape.Circle(1) }
pub func pm() -> Mode { return Mode.fast }
pub func take(o: Opt[Int]) -> Int { return 1 }
pub func same(a: Colour, b: Colour) -> Bool { return a == b }
"""

MAIN = """import other
{top}
func main() {{
{body}
}}
"""


def private(name, frm="src/other.iron", to="src/main.iron"):
    return f"enum '{name}' is private to {frm} and not visible from {to}"


failures = []


def check(files, command="check"):
    """The (code, message) of each error, and standard output."""
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        (root / "src").mkdir()
        (root / "iron.toml").write_text(MANIFEST)
        for name, text in files.items():
            (root / "src" / name).write_text(text)
        p = subprocess.run([str(IRON), command], cwd=root, capture_output=True, text=True,
                           env=ENV, timeout=300)
        return p.returncode, ERROR.findall(p.stdout + p.stderr), p.stdout


def expect(name, got, want):
    if got != want:
        failures.append(f"{name}:\n  expected {want}\n  got      {got}")


def case(name, body, want, top="", files=None, command="check", output=None):
    """`want`: the names of the enums each E0320 names, one per error; no
    other error is allowed. `output`: the last line printed by `iron run`."""
    srcs = {"other.iron": OTHER, "main.iron": MAIN.format(top=top, body=body)}
    srcs.update(files or {})
    rc, errors, out = check(srcs, command)
    expect(name, sorted(errors), sorted(("E0320", private(e)) for e in want))
    expect(f"{name}: exit status", rc != 0, bool(want))
    if output is not None:
        expect(f"{name}: output", out.strip().splitlines()[-1:], [output])


def rejected():
    for name, body, want in [
        ("unit variant", "val c = Colour.Red", ["Colour"]),
        ("payload variant", "val s = Shape.Circle(1)", ["Shape"]),
        ("lowercase unit variant", "val m = Mode.fast", ["Mode"]),
        ("lowercase payload variant", "val m = Mode.slow(1)", ["Mode"]),
        ("generic enum", "val s = Opt.Some(1)", ["Opt"]),
        ("generic enum, annotated", "val s: Opt[Int] = Opt.None", ["Opt"]),
        ("generic enum, as an argument", "val n = take(Opt.Some(1))", ["Opt"]),
        ("nested construction", "val q = Wrap.W(Shape.Circle(1))", ["Wrap", "Shape"]),
        ("list literal", "val l = [Colour.Red, Colour.Green]", ["Colour", "Colour"]),
        ("comparison", 'println("{pmk() == Colour.Red}")', ["Colour"]),
        ("assignment", "var c = pmk()\n    c = Colour.Green\n    println(\"{same(c, c)}\")",
         ["Colour"]),
        ("lambda", "val g = func() -> Bool { return same(pmk(), Colour.Red) }", ["Colour"]),
        ("nested block", 'if true { println("{same(pmk(), Colour.Red)}") }', ["Colour"]),
        ("qualified unit arms",
         "match pmk() {\n Colour.Red -> { }\n Colour.Green -> { }\n }", ["Colour", "Colour"]),
        ("qualified payload arm",
         "match pshape() {\n Shape.Circle(r) -> { println(\"{r}\") }\n else -> { }\n }",
         ["Shape"]),
        ("unqualified payload arms",
         "match pshape() {\n Circle(r) -> { }\n Square(r) -> { }\n }", ["Shape", "Shape"]),
        # Was `private symbol 'Red'` from the resolver, judged against
        # whichever enum's `Red` the lookup by name found.
        ("unqualified unit arms",
         "match pmk() {\n Red -> { }\n Green -> { }\n }", ["Colour", "Colour"]),
        ("lowercase qualified unit arm", "match pm() {\n Mode.fast -> { }\n else -> { }\n }",
         ["Mode"]),
        ("lowercase qualified payload arm",
         "match pm() {\n Mode.slow(x) -> { }\n else -> { }\n }", ["Mode"]),
        ("lowercase unqualified unit arm", "match pm() {\n fast -> { }\n else -> { }\n }",
         ["Mode"]),
    ]:
        case(name, "    " + body, want)

    case("method body", "", ["Colour"],
         top="object Holder {\n    val n: Int\n    func f() -> Bool { return same(pmk(), Colour.Red) }\n}")
    case("test block", "", ["Colour"],
         top='test "t" {\n    val c = Colour.Red\n}')
    case("global initializer", "", ["Colour"], top="val G2 = Colour.Red")
    case("uncalled function", "", ["Colour"],
         top="func unused() -> Bool { return same(pmk(), Colour.Red) }")
    case("generic function instantiated twice", "    println(\"{g(1)} {g(true)}\")",
         ["Colour"],
         top="func g[T](x: T) -> Bool { return same(pmk(), Colour.Red) }")

    # An interface default is written in the file of the interface: one of
    # src/main.iron does not reach a private enum of src/other.iron, whoever
    # implements it.
    for name, *stmt in [
        ("construction", "return same(pmk(), Colour.Red)", "Colour"),
        ("qualified arm",
         "match pmk() {\n Colour.Red -> { return true }\n else -> { return false }\n }", "Colour"),
        ("unqualified payload arm",
         "match pshape() {\n Circle(r) -> { return true }\n else -> { return false }\n }",
         "Shape"),
        ("unqualified unit arm",
         "match pmk() {\n Red -> { return true }\n else -> { return false }\n }", "Colour"),
    ]:
        stmt, enum = stmt
        top = ("pub interface Ask {\n    readonly func ask() -> Bool {\n        %s\n    }\n}\n"
               "object Me impl Ask { val n: Int }" % stmt)
        case(f"interface default of main.iron, {name}",
             "    println(\"{Me(1).ask()}\")", [enum],
             top=top)
    case("interface default of main.iron, implementor in a third file",
         "    println(\"{Th(1).ask()}\")", ["Colour"],
         top="pub interface Ask {\n    readonly func ask() -> Bool {\n"
             "        return same(pmk(), Colour.Red)\n    }\n}",
         files={"third.iron": "import main\npub object Th impl Ask { pub val n: Int }\n"})


def accepted():
    for name, body in [
        ("holding a value", "val c = pmk()\n    println(\"{same(c, c)}\")"),
        ("passing it back", "println(\"{same(pmk(), pmk())}\")"),
        ("comparing held values", "val a = pmk()\n    val b = pmk()\n    println(\"{a == b}\")"),
        ("match with else only", "match pmk() {\n else -> { }\n }"),
        ("pub enum construction", "val a = PubE.A\n    val b = PubE.B(1)"),
        ("pub enum qualified arms", "match PubE.B(2) {\n PubE.A -> { }\n PubE.B(r) -> { }\n }"),
        ("pub enum bare arms", "match PubE.B(2) {\n A -> { }\n B(q) -> { }\n }"),
        # #1595: a type annotation naming a private enum of another file is
        # not decided yet, and accepted today. Pinned so that a change to it
        # is seen here.
        ("type annotations (#1595)",
         "val c: Colour = pmk()\n    val l: [Colour] = [pmk()]\n"
         "    val f = func(x: Colour) -> Bool { return same(x, x) }"),
    ]:
        case(name, "    " + body, [])

    own = """enum Own { Red, Big(Int) }
func pick(o: Own) -> Int {
    match o {
        Own.Red -> { return 1 }
        Own.Big(n) -> { return n }
    }
}
func bare(o: Own) -> Int {
    match o {
        Red -> { return 10 }
        Big(n) -> { return n * 10 }
    }
}"""
    case("own private enum", '    println("{pick(Own.Red)} {pick(Own.Big(2))} {bare(Own.Red)} '
         '{bare(Own.Big(3))}")', [], top=own, command="run", output="1 2 10 30")

    # #1705: a bare arm of the subject's own enum, while a private enum of
    # another file has a variant of the same name, whatever that file's name.
    mine = "enum Mine { Red, Blue }"
    body = ('    val m = Mine.Red\n    match m {\n        Red -> { println("mine red") }\n'
            '        Blue -> { println("blue") }\n    }')
    for other in ["aaa.iron", "zzz.iron"]:
        srcs = {other: "enum Colour { Red, Green }\n",
                "main.iron": f"{mine}\nfunc main() {{\n{body}\n}}\n"}
        rc, errors, out = check(srcs, "run")
        expect(f"#1705 with {other}", errors, [])
        expect(f"#1705 with {other}: output", out.strip().splitlines()[-1:], ["mine red"])

    # A generic function of other.iron is the code of other.iron, wherever
    # it is instantiated.
    gen = """pub func gk[T](x: T) -> Int {
    val c = Colour.Red
    match pshape() {
        Circle(r) -> { return r }
        else -> { return 0 }
    }
}
"""
    case("generic function of the enum's file", '    println("{gk(1)} {gk(true)}")', [],
         files={"other.iron": OTHER + gen}, command="run", output="1 1")

    # An interface default of other.iron uses other.iron's private enum,
    # also inside a reflection loop over its implementor of main.iron.
    iface = """pub interface Ask {
    readonly func ask() -> Int {
        var n = 0
        val c = Colour.Green
        match c {
            Colour.Red -> { n += 100 }
            Green -> { n += 1 }
        }
        match pshape() {
            Circle(r) -> { n += r }
            else -> { }
        }
        comptime for f in fields(Self) {
            match Colour.Red {
                Red -> { n += 10 }
                Colour.Green -> { }
            }
        }
        return n
    }
}
"""
    case("interface default of the enum's file", '    println("{Me(1, 2).ask()}")', [],
         top="pub object Me impl Ask {\n    pub val a: Int\n    pub val b: Int\n}",
         files={"other.iron": OTHER + iface}, command="run", output="22")

    # An interface default of main.iron uses main.iron's own private enum,
    # implemented by an object of other.iron.
    top = """enum Loc { L, R(Int) }
pub interface Ask {
    readonly func ask() -> Int {
        match Loc.R(4) {
            L -> { return 0 }
            Loc.R(n) -> { return n }
        }
    }
}"""
    case("interface default of main.iron, its own enum, implementor in other.iron",
         '    println("{Ot(1).ask()}")', [], top=top,
         files={"other.iron": OTHER + "import main\npub object Ot impl Ask { pub val n: Int }\n"},
         command="run", output="4")


rejected()
accepted()
if failures:
    print("\n".join(failures))
    print(f"FAIL: {len(failures)}")
    sys.exit(1)
print("PASS")
