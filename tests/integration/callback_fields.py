"""Calling a callback stored in a field uses the function's signature."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile


BUTTON = """pub object Button {
    pub val on_click: func(Int) -> String
    pub var value: func() -> Int
    pub init(f: func(Int) -> String) {
        self.on_click = f
        self.value = func() -> Int { return 2 }
    }
}
pub func button() -> Button {
    val label = "clicked"
    return Button(func(n: Int) -> String { return "{label} {n}" })
}
"""
CLIENT = """import button
func main() {
    var b = button()
    println(b.on_click(4))
    println("{b.value()}")
    b.value = func() -> Int { return 7 }
    val get = b.value
    println("{get()} {b.value()}")
    println(button().on_click(5))
}
"""


WRONG = """func inc(n: Int) -> Int { return n + 1 }
object Holder { val f: func(Int) -> Int }
func main() {
    val h = Holder(inc)
    println("{h.f("seven")}")
}
"""
GROW = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    init(i: Int) { self.note = name(i + 10) }
}
func two(p: *Holder, n: Int) { println(p.note.upper()) }
func grl(var l: [Holder]) -> Int {
    for i in range(40) { l.push(Holder(i)) }
    return 1
}
object Op {
    var f: func(*Holder, Int) -> Void
    init() { self.f = two }
}
func main() {
    var ys: [Holder] = [Holder(1), Holder(2)]
    val v = ys.view()
    val o = Op()
    o.f(v[0], grl(ys))
}
"""
CASES = [
    ("""func total(v: View[Int]) -> Int {
    var t = 0
    for x in v { t = t + x }
    return t
}
object Holder { val f: func(View[Int]) -> Int }
func main() {
    val xs: [Int] = [3, 4]
    val h = Holder(total)
    println("{h.f(xs)}")
}
""", "7"),
    ("""object Holder {
    val note: String
}
object Reg {
    val f: func(*Holder) -> String
}
func take(p: *Holder) -> String { return p.note.upper() }
func main() {
    val h = Holder("a")
    val r = Reg(take)
    println(r.f(h))
}
""", "A"),
    ("""object El {
    var n: Int
    init(k: Int) { self.n = k }
}
func peek(p: *El) -> Int { return p.n }
object Desk {
    var e: El
    var fl: func(*El) -> Int
    init() { self.e = El(5)  self.fl = peek }
    func run() -> Int { return self.fl(self.e) }
}
func main() {
    var d = Desk()
    println("{d.run()}")
}
""", "5"),
    ("""object H { val n: Int }
object R { val f: func(?*H) -> Int }
func read(p: ?*H) -> Int {
    if p != null { return p.n }
    return 0
}
func main() {
    val xs = [H(8)]
    val rs = [R(read)]
    println("{rs[0].f(xs[0])} {rs[0].f(null)}")
}
""", "8 0"),
]


def check_arguments(compiler, root):
    src = root / "call.iron"
    program = root / "call"
    for mode in ("off", "on", "strict"):
        flag = "--borrow-check=" + mode
        for code, error in [(WRONG, "E0217"), (GROW, "E0377")]:
            src.write_text(code, encoding="utf-8")
            r = subprocess.run([compiler, "check", flag, str(src)], cwd=root,
                               capture_output=True, text=True)
            assert r.returncode == 1 and error in r.stderr, (mode, error, r.stderr)
        for code, expected in CASES:
            src.write_text(code, encoding="utf-8")
            subprocess.run([compiler, "build", "--dev", flag, str(src), "-o", str(program)],
                           cwd=root, check=True)
            out = subprocess.check_output([str(program)], text=True)
            assert out.strip() == expected, (mode, code, out)


def check_package(iron, root):
    (root / "iron.toml").write_text(
        '[package]\nname = "callbacks"\nversion = "0.1.0"\ntype = "bin"\n', encoding="utf-8")
    src = root / "src"
    src.mkdir()
    (src / "button.iron").write_text(BUTTON, encoding="utf-8")
    source = src / "main.iron"
    source.write_text(CLIENT, encoding="utf-8")
    out = subprocess.check_output([iron, "run"], cwd=root, text=True)
    assert out.strip().endswith("clicked 4\n2\n7 7\nclicked 5"), out
    for args, error in [('()', 'E0216'), ('("seven")', 'E0217')]:
        source.write_text(CLIENT.replace("on_click(4)", "on_click" + args), encoding="utf-8")
        r = subprocess.run([iron, "check"], cwd=root, capture_output=True, text=True)
        assert r.returncode == 1 and error in r.stderr + r.stdout, (args, r.stdout, r.stderr)


def check_library(iron, compiler, root, mode):
    flag = "--borrow-check=" + mode
    (root / "iron.toml").write_text(
        '[package]\nname = "buttons"\nversion = "0.1.0"\ntype = "lib"\n', encoding="utf-8")
    src = root / "src"
    src.mkdir()
    (src / "lib.iron").write_text(BUTTON, encoding="utf-8")
    subprocess.run([iron, "build", flag], cwd=root, check=True)
    target = root / "target"
    stub = (target / "buttons.iron-stub").read_text(encoding="utf-8")
    package = root / "package.iron"
    app = """func main() {
    val b = Button(func(n: Int) -> String { return "n{n}" })
    println(b.on_click(4))
    println("{b.value()}")
    println(button().on_click(5))
}
"""
    package.write_text(
        f'-- @file: "buttons.iron-stub" @line: 1 @lines: {len(stub.splitlines())}\n{stub}'
        f'-- @file: "app.iron" @line: 1\n{app}', encoding="utf-8")
    program = root / "client"
    subprocess.run([compiler, "build", flag, "--packed-source", str(package),
                    "-L" + str(target), "-lbuttons", "-o", str(program)], cwd=root, check=True)
    out = subprocess.check_output([str(program)], text=True)
    assert out.strip() == "n4\n2\nclicked 5", (mode, out)

    # Calling the function still reads the field, so it must be visible.
    private = BUTTON.replace("pub val on_click", "val on_click")
    package.write_text(
        f'-- @file: "button.iron" @line: 1 @lines: {len(private.splitlines())}\n{private}'
        f'-- @file: "app.iron" @line: 1\n{app}', encoding="utf-8")
    r = subprocess.run([compiler, "check", flag, "--packed-source", str(package)],
                       cwd=root, capture_output=True, text=True)
    assert r.returncode == 1 and "E0320" in r.stderr, (mode, r.stderr)


def check_corpus(compiler, root):
    src = Path(__file__).resolve().parents[1] / "conventional/accept/closures/pub_callback_field.iron"
    expected = src.with_suffix(".expected").read_text(encoding="utf-8").strip()
    program = root / "alert"
    for mode in ("off", "on", "strict"):
        subprocess.run([compiler, "build", "--borrow-check=" + mode,
                        str(src), "-o", str(program)], cwd=root, check=True)
        out = subprocess.check_output([str(program)], text=True)
        assert out.strip() == expected, (mode, out)


if __name__ == "__main__":
    os.environ["IRON_OFFLINE"] = "1"
    iron = str(Path(sys.argv[1]).resolve())
    compiler = str(Path(sys.argv[2]).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        check_package(iron, Path(tmp))
    # `iron build` of a library is not there on Windows yet (#3736).
    for mode in ("off", "on", "strict") if sys.platform != "win32" else ():
        with tempfile.TemporaryDirectory() as tmp:
            check_library(iron, compiler, Path(tmp), mode)
    with tempfile.TemporaryDirectory() as tmp:
        check_corpus(compiler, Path(tmp))
        check_arguments(compiler, Path(tmp))
