"""A method called through a null-checked `?*T` is given what the pointer refers
to, whatever object T is and wherever the pointer is kept (#3843)."""
from pathlib import Path
import subprocess
import sys
import tempfile

METHODS = """
    readonly func get() -> Int { return self.n }
    readonly func with(k: Int) -> Int { return self.n * k }
    func bump(k: Int) -> Int {
        self.n += k
        return self.n
    }
}
"""
CELLS = {
    # given to a method by its address, also when the method only reads it
    "nocopy": "nocopy object Cell {\n    var n: Int\n    init() { self.n = 4 }" + METHODS,
    "box": """object Cell {
    var n: Int
    val b: Box[Int]
    init() {
        self.n = 4
        self.b = Box(7)
    }""" + METHODS,
    # given by its value
    "plain": "object Cell {\n    var n: Int\n    init() { self.n = 4 }" + METHODS,
    "text": """object Cell {
    var n: Int
    val b: String
    init() {
        self.n = 4
        self.b = "ab" + "{self.n}"
    }""" + METHODS,
}
CHECKED = """object H {
    var p: ?*Cell
    init(p: ?*Cell) { self.p = p }
    readonly func look() -> Int {
        if self.p != null { return self.p.with(5) }
        return 0
    }
}
func par(p: ?*Cell) -> Int {
    if p != null { return p.with(2) }
    return 0
}
func after(p: ?*Cell) -> Int {
    if p == null { return -1 }
    return p.get() + p.with(2)
}
func plain(p: *Cell) -> Int { return p.with(2) }
func both(p: ?*Cell, q: ?*Cell) -> Int {
    if p != null and q != null { return p.with(q.get()) }
    return 0
}
func main() {
    var c = Cell()
    var p: ?*Cell = null
    println("{par(p)} {after(p)}")
    p = c
    if p != null { println("a {p.get()} {p.with(3)} {p.n}") }
    val q: ?*Cell = c
    if q != null { println("b {q.get()} {q.with(3)}") }
    println("{par(c)} {par(p)} {plain(c)} {after(q)} {both(p, q)}")
    val h = H(c)
    if h.p != null { println("c {h.p.get()}") }
    println("h {h.look()}")
    val w = c.bump(1)
    if p != null { 
        val f = func() -> Int {
            if q != null { return q.get() }
            return 0
        }
        println("d {p.get()} {w} {f()}")
    }
    while p != null { 
        println("e {p.get()}")
        p = null 
    }
}
"""
CHECKED_OUT = """0 -1
a 4 12 4
b 4 12
8 8 8 12 16
c 4
h 20
d 5 5 5
e 5
"""
UNCHECKED = """func raw(p: ?*unchecked Cell) -> Int {
    if p != null { return p.with(10) + p.bump(1) }
    return 0
}
func main() {
    var c = Cell()
    println("{raw(Ptr.of(c))} {raw(null)} {c.n}")
}
"""
UNCHECKED_OUT = "45 0 5\n"
INTERFACE = """interface S {
    readonly func get() -> Int
}
nocopy object A impl S {
    var n: Int
    init() { self.n = 4 }
    readonly func get() -> Int { return self.n }
}
object B impl S {
    var n: Int
    init() { self.n = 5 }
    readonly func get() -> Int { return self.n }
}
func through(p: ?*S) -> Int {
    if p != null { return p.get() }
    return 0
}
func main() {
    var a: S = A()
    var b: S = B()
    println("{through(a)} {through(b)} {through(null)}")
}
"""


def run(compiler, root):
    programs = [("interface", INTERFACE, "4 5 0\n", ("off", "on", "strict"))]
    for name, cell in CELLS.items():
        programs.append((name, cell + CHECKED, CHECKED_OUT, ("off", "on", "strict")))
        # an unchecked pointer is E0374 where the borrow checker runs
        programs.append((name + "-unchecked", cell + UNCHECKED, UNCHECKED_OUT, ("off",)))
    src, out = root / "receiver.iron", root / "receiver"
    failed = 0
    for name, code, want, modes in programs:
        src.write_text(code, encoding="utf-8")
        for flags in [["--borrow-check=" + mode] for mode in modes] + [["--borrow-check=off", "--no-optimize"]]:
            built = subprocess.run([compiler, "build", *flags, str(src), "-o", str(out)],
                                   cwd=root, capture_output=True, text=True)
            got = built.stderr
            if built.returncode == 0:
                got = subprocess.run([str(out)], capture_output=True, text=True).stdout
            if got != want:
                failed += 1
                print(f"FAIL {name} {' '.join(flags)}\n{got}")
    assert not failed, f"{failed} failed"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(str(Path(sys.argv[1]).resolve()), Path(tmp))
