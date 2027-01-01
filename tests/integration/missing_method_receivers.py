"""A method the receiver does not have is E0220, reported once, whatever form
the receiver has and whatever its type is, as a statement and as a value
(#2463). A call that is right stays right: the last program runs."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess
import sys
import tempfile

PRELUDE = """interface Shape { readonly func total() -> Int }
object Circle impl Shape {
    var r: Int
    init(r: Int) { self.r = r }
    readonly func total() -> Int { return self.r }
}
object Pair[A, B] {
    val a: A
    val b: B
    readonly func first() -> A { return self.a }
}
enum E { A(Int), B }
enum F { Bad }
object W {
    var c: Circle
    var n: Int
    var f: Float32
    var b: Bool
    var e: E
    var sb: StringBuilder
    var osb: StringBuilder?
    var sh: Shape
    var hs: shared Circle
    var g: Pair[Int, String]
    init() {
        self.c = Circle(1)
        self.n = 1
        self.f = 1.5
        self.b = true
        self.e = E.B
        self.sb = StringBuilder.new()
        self.osb = StringBuilder.new()
        self.sh = Circle(2)
        self.hs = shared Circle(3)
        self.g = Pair(1, "x")
        @INIT@
    }
    func narrowed() {
        if self.sh is Circle { @NARROWED@ }
    }
}
func circle() -> Circle { return Circle(1) }
func handle() -> shared Circle { return shared Circle(1) }
func num() -> Int { return 1 }
func truth(b: Bool) -> Bool { return b }
func gen() -> Pair[Int, Int] { return Pair(1, 2) }
func two(a: Int, b: Int) -> Int { return a + b }
func through(p: *Circle, q: *E, i: *Int, g: *Pair[Int, Int], r: *Result[Int, F]) {
    @PTR@
}
func files(h: shared FileHandle) {
    @FILE@
}
func generic[T](x: T) {
    @GENERIC@
}
func main() {
    generic(1)
    val w = W()
    val hw = shared W()
    val c = Circle(1)
    val h = shared Circle(1)
    val n = 1
    val i8: Int8 = 1
    val u: UInt = 1
    val f = 1.5
    val f32: Float32 = 1.5
    val b = true
    val e = E.B
    val he = shared E.B
    val g = Pair(1, 2)
    val hg = shared Pair(1, 2)
    val xs = [1]
    val cs = [Circle(1)]
    val sbs = [StringBuilder.new()]
    val fn = func() -> Int { return 1 }
    val sh: Shape = Circle(1)
    @MAIN@
}
"""
PLACES = {
    "MAIN": """c h n i8 u f f32 b e he g hg sh fn
        circle() handle() num() truth(b) gen() fn() (n%100) (f32) (n==1) "lit"
        xs[0] cs[0] cs[0].r sbs[0] h.r circle().r hw.sb hw.hs hw.c.r
        w.c w.n w.f w.b w.e w.sb w.osb w.sh w.hs w.g w.c.r
        E.A(1) Circle(1) Circle Pair Int StringBuilder""".split(),
    "PTR": ["p", "q", "i", "g", "r", "p.r"],
    "INIT": ["self.sb", "self.n", "self.c"],
    "NARROWED": ["self.sh"],
    "GENERIC": ["x"],
    "FILE": ["h"],
}
# (place, call, what the message says, what the help says)
SAID = [
    ("MAIN", "(n % 100).to_float()", "no method 'to_float' on type 'Int'", "Float(x)"),
    ("MAIN", "n.to_float()", "no method 'to_float' on type 'Int'", "Float(x)"),
    ("MAIN", "w.f.to_int32()", "no method 'to_int32' on type 'Float32'", "Int32(x)"),
    ("MAIN", "w.n.push(1)", "no method 'push' on type 'Int'", ""),
    ("MAIN", "xs[0].two(1)", "no method 'two' on type 'Int'", ""),
    ("MAIN", "cs[0].totl()", "no method 'totl' on type 'Circle'", "total"),
    ("MAIN", "he.flip()", "no method 'flip' on enum 'E'", "enums have no methods"),
    ("PTR", "r.is_ok()", "no method 'is_ok' on enum 'Result[Int, F]'", "through a pointer"),
    ("FILE", "h.take()", "no method 'take' on type 'FileHandle'", ""),
]
RIGHT = """object Btn {
    val cb: func(Int) -> Int
    val n: Int
    init() {
        self.cb = func(n: Int) -> Int { return n + 1 }
        self.n = 3
    }
    readonly func me() -> Int { return self.n }
}
object Keep[T] {
    val v: T
    readonly func get() -> T { return self.v }
    readonly func nothing() {}
}
func make() -> Btn { return Btn() }
func keep() -> Keep[Int] { return Keep(8) }
func main() {
    val b = Btn()
    val bs = [Btn()]
    val hb = shared Btn()
    val i8: Int8 = 5
    val fs: [Float32] = [1.5]
    val ts = [true]
    println("{b.cb(1)} {bs[0].cb(2)} {hb.cb(3)}")
    println("{bs[0].me()} {make().me()} {hb.me()}")
    println(i8.to_string() + (i8 + i8).to_string() + fs[0].to_string() + ts[0].to_string())
    println((1 == 2).to_string() + (3).to_string() + (2.5).to_string())
    keep().nothing()
    println("{keep().get()}")
}
"""
RIGHT_OUT = "2 3 4\n3 3 3\n5101.5true\nfalse32.5\n8\n"


def program(place, call, value):
    text = f"val z = {call}" if value else call
    if place == "MAIN" and call.startswith("w.osb."):
        text = f"if w.osb != null {{ {text} }}"
    source = PRELUDE
    for name in PLACES:
        source = source.replace(f"@{name}@", text if name == place else f"val unused_{name.lower()} = 0")
    return source


def main():
    compiler = Path(sys.argv[1]).resolve()
    cells = []
    for place, receivers in PLACES.items():
        for r in receivers:
            for value in (False, True):
                # a line that starts with a bracket continues the line before
                if value or r[0] != "(":
                    cells.append((place, f"{r}.nope(1)", value, "'nope'", ""))
    cells += [(p, c, True, msg, hlp) for p, c, msg, hlp in SAID]
    failures = []

    def run(cell):
        place, call, value, message, hlp = cell
        with tempfile.TemporaryDirectory(prefix="iron_missing_method_") as temp:
            path = Path(temp) / "a.iron"
            path.write_text(program(place, call, value))
            got = subprocess.run([compiler, "check", path], cwd=temp, text=True,
                                 capture_output=True, timeout=120)
        errors = re.findall(r"error\[(E\d+)\]: (.*)", got.stderr)
        if got.returncode == 0 or len(errors) != 1 or errors[0][0] != "E0220" \
                or message not in errors[0][1] or hlp not in got.stderr:
            how = "value" if value else "statement"
            return f"{place} {call} as a {how}: status {got.returncode}, {errors or got.stderr[-600:]}"
        return None

    with ThreadPoolExecutor(4) as pool:
        failures += [f for f in pool.map(run, cells) if f]

    with tempfile.TemporaryDirectory(prefix="iron_missing_method_") as temp:
        path = Path(temp) / "right.iron"
        path.write_text(RIGHT)
        got = subprocess.run([compiler, "run", path], cwd=temp, text=True,
                             capture_output=True, timeout=300)
        if got.returncode != 0 or got.stdout != RIGHT_OUT:
            failures.append(f"right.iron: status {got.returncode}\n{got.stdout}{got.stderr[-2000:]}")
    for f in failures:
        print("FAIL:", f)
    print(f"{len(cells)} calls, {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
