"""An assignment outside a local cannot replace one of its fields (#2371)."""
from pathlib import Path
import subprocess
import sys
import tempfile


PROGRAM = """object Desk {
    var name: String?
    init() { self.name = "a name" }
}
object Counter {
    var n: Int
    init() { self.n = 0 }
    func tick() {
        var d = Desk()
        if d.name != null {
            self.n = self.n + 1
            println(d.name.upper())
        }
    }
}
var total = 0
func tick(var c: Counter) {
    var d = Desk()
    if d.name != null {
        c.n = c.n + 1
        println(d.name.upper())
    }
    if d.name != null {
        total = total + 1
        println(d.name.upper())
    }
}

func main() { var c = Counter()  c.tick()  tick(c) }
"""
OBJECTS = PROGRAM.split("func tick(var")[0] + """
object Office {
    var inner: Desk
    init() { self.inner = Desk() }
}
func touch() { total += 1 }
"""
READ = 'println(d.name.upper())'
NEGATIVE = [
    "func f(var a: Desk, var d: Desk) { if d.name != null { a.name = null  READ } }",
    "func f(var d: Desk) { if d.name != null { total += 1  READ } }",
    "func f() { var d = Desk()  if d.name != null { d.name = null  READ } }",
    "func f() { var d = Desk()  if d.name != null { touch()  READ } }",
    """func f() {
    var o = Office()
    var replacement = Desk()
    if o.inner.name != null {
        o.inner = replacement
        println(o.inner.name.upper())
    }
}
""",
]


def run(compiler, root):
    src = root / "local.iron"
    out = root / "local"
    for mode in ("off", "on", "strict"):
        flag = "--borrow-check=" + mode
        for code in [PROGRAM, PROGRAM.replace("var d = Desk()", "val d = Desk()")]:
            src.write_text(code, encoding="utf-8")
            subprocess.run([compiler, "build", "--dev", flag, str(src), "-o", str(out)],
                           cwd=root, check=True)
            result = subprocess.check_output([str(out)], text=True)
            assert result == "A NAME\n" * 3, (mode, result)
        for body in NEGATIVE:
            src.write_text(OBJECTS + body.replace("READ", READ) + "\nfunc main() {}\n",
                           encoding="utf-8")
            r = subprocess.run([compiler, "check", flag, str(src)], cwd=root,
                               capture_output=True, text=True)
            assert r.returncode == 1 and "error[E0204]" in r.stderr, (mode, body, r.stderr)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(str(Path(sys.argv[1]).resolve()), Path(tmp))
