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
"""

# One statement per kind of use: (statement, the E0320 messages it gets
# from src/main.iron, without the note of a reflection loop).
PRIVATE = "is private to src/other.iron and not visible from src/main.iron"
def symbol(name):
    return f"private symbol '{name}' (declared in src/other.iron) is not visible from src/main.iron"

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
    # What the file may use.
    "own private function": ("n += mine()", []),
    "own private object": ("n += Mine(1).v", []),
    "pub function": ("n += open()", []),
    "pub global": ("n += OPEN_G", []),
    "pub method": ("n += r.pub_m()", []),
    "pub field": ("n += r.id", []),
}

MAIN = """import other
func mine() -> Int {{ return 3 }}
object Mine {{ val v: Int }}
func main() {{
    var n = 0
    var r = Rec(1)
{body}
    println("{{n}}")
}}
"""

failures = []


def check(files, command="check"):
    """The (code, message) of each error and the files the errors point at."""
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        (root / "src").mkdir()
        (root / "iron.toml").write_text(MANIFEST)
        for name, text in files.items():
            (root / "src" / name).write_text(text)
        p = subprocess.run([str(IRON), command], cwd=root, capture_output=True, text=True,
                           env=ENV, timeout=300)
        out = p.stdout + p.stderr
        at = re.findall(r"^\s*--> (\S+?):\d+:\d+", out, re.M)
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


def interface_default():
    # A default body is written in the file of the interface. Copied into
    # an implementor of another file it reads the implementor's private
    # fields through `self.(f)` and builds it with Fields[Self], and it is
    # still that file's code for every name written in it. (The
    # implementor is pub: Fields[Self] of a private one of another file
    # is #1594.)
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


matrix()
reflective_access()
generated_forms()
generic_function()
interface_default()
issue_program()
if failures:
    print("\n".join(failures))
    print(f"FAIL: {len(failures)}")
    sys.exit(1)
print("PASS")
