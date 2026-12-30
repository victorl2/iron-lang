"""An init and another callable cannot occupy one name (#2524)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def check(src, line):
    path.write_text(src + "\nfunc main() {}\n")
    r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
    if line is None:
        assert r.returncode == 0, (src, r.stderr)
    else:
        assert r.returncode == 1 and r.stderr.count("error[E0201]") == 1, (src, r.stderr)
        error = r.stderr.split("error[E0201]", 1)[1]
        assert f"collision.iron:{line}:" in error.splitlines()[1], (src, r.stderr)


with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "collision.iron"
    init = "init other(n: Int) { self.n = n }"
    method = "func other() {}"
    for a, b in [
        (init, method),
        (init, "readonly func other() -> Int { return self.n }"),
        (init, "static func other() -> Int { return 0 }"),
        ("init(n: Int) { self.n = n }", "func init() {}"),
    ]:
        for first, second in [(a, b), (b, a)]:
            check("object P { val n: Int\n" + first + "\n" + second + "\n}", 3)
    check("object P {\n init() {}\n func init() {}\n}", 3)
    check("object P {\n func init() {}\n init() {}\n}", 3)
    check("object P { val n: Int\n" + init + "\n}\npatch object P {\n" + method + "\n}", 5)
    check("object P[T] { val n: T\n init other(n: T) { self.n = n }\n" + method + "\n}", 3)
    check("interface I { func other() }\nobject P impl I { val n: Int\n" +
          method + "\n" + init + "\n}", 4)
    field = "val other: func(Int) -> Int"
    callback = "init other(f: func(Int) -> Int) { self.other = f }"
    for first, second in [(field, callback), (callback, field)]:
        check("object P {\n" + first + "\n" + second + "\n}", 3)
    check("object P { val n: Int\n" + init + "\n func show() {}\n}", None)
    check("object P { val other: Int\n init other(n: Int) { self.other = n }\n}", None)
    check("object P {}\nobject Q { func other() {} }", None)
