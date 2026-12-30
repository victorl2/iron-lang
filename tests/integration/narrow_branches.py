"""A branch sees the conditions that led to it, and no other arm (#2352)."""
from pathlib import Path
import subprocess
import sys
import tempfile

HEAD = """object P {
    var n: Int
    var name: String
    init(n: Int) { self.n = n  self.name = "name number {n}" }
}
object H {
    var slot: P?
    init() { self.slot = P(7) }
}
object O {
    var h: H
    init() { self.h = H() }
}
enum E { A, B, C }
func show(n: Int) { println("shown {n}") }
func clear(var p: P?) -> Bool { p = null  return false }
"""
PROGRAM = HEAD + """
func f(o: O) {
    if o.h.slot != null {
        if o.h.slot.n > 5 { show(1) } else { println("small {o.h.slot.name}") }
    }
}
func g(k: Int) {
    var x: P? = P(1)
    if x != null {
        if k == 1 { x = null } else { println("else {x.name}") }
    }
}
func h(var p: P?, k: Int) {
    if p == null { return }
    if k == 1 { show(1) } elif k == 2 { println(p.name) } else { println("{p.n}") }
}
func j(var p: P?, k: E) {
    if p == null { return }
    match k {
        E.A -> { p = null }
        E.B -> { println(p.name) }
        else -> { println("{p.n}") }
    }
}
func main() {
    f(O())
    g(2)
    var q: P? = P(4)
    h(q, 2)
    h(q, 3)
    j(q, E.B)
    j(q, E.C)
}
"""
EXPECTED = "shown 1\nelse name number 1\nname number 4\n4\nname number 4\n4\n"


def matrix():
    # Check every combination of place and branch, then move the read
    # below the join. The earlier write or call must still end the check.
    for init, place, write in [
        ("var x: P? = P(1)", "x", "x = null"),
        ("", "p", "show(1)"),
        ("", "o.h.slot", "show(1)"),
    ]:
        for branch in [
            "if n == 0 { WRITE } else { READ }",
            "if n == 0 { } elif n == 1 { WRITE } elif n == 2 { READ }",
            "match k { E.A -> { WRITE }\n E.B -> { READ }\n else -> { READ } }",
            "match k { E.A -> { }\n E.B -> { WRITE }\n else -> { READ } }",
        ]:
            start = HEAD + "func test(var p: P?, o: O, k: E, n: Int) {\n" + init
            start += "\nif " + place + " != null {\n" + branch.replace("WRITE", write)
            read = "println(" + place + ".name)"
            end = "\n}\n}\nfunc main() {}\n"
            yield start.replace("READ", read) + end, True
            yield start.replace("READ", "") + "\n" + read + end, False
    for body in [
        "if clear(p) { } else { println(p.name) }",
        "if false { } elif clear(p) { } else { println(p.name) }",
        "if true { show(1)  println(p.name) }",
        "match k { E.A -> { show(1)  println(p.name) }\n else -> { } }",
    ]:
        yield HEAD + "func test(var p: P?, k: E) { if p != null {\n" + body + "\n} }\nfunc main() {}", False


def run(compiler, root):
    source = root / "branches.iron"
    exe = root / "branches"
    for mode in ("off", "on", "strict"):
        flag = "--borrow-check=" + mode
        source.write_text(PROGRAM, encoding="utf-8")
        subprocess.run([compiler, "build", "--dev", flag, str(source), "-o", str(exe)],
                       cwd=root, check=True)
        output = subprocess.check_output([str(exe)], text=True)
        assert output == EXPECTED, output
        for text, ok in matrix():
            source.write_text(text, encoding="utf-8")
            r = subprocess.run([compiler, "check", flag, str(source)], cwd=root,
                               text=True, capture_output=True)
            assert r.returncode == (0 if ok else 1), (mode, text, r.stderr)
            if not ok:
                assert "error[E0204]" in r.stderr, (mode, text, r.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        run(str(Path(sys.argv[1]).resolve()), Path(directory))
