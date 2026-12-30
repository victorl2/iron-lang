"""An unrelated fill with the same value id cannot change local storage (#1963)."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

LOCAL = """
func loc() -> Int {
    var ys = fill(100, 0)
    ys[3] = 4
    return ys[3]
}
"""
ESCAPE = """
func mk() -> [Int] {
    var xs = fill(100, 0)
    return xs
}
"""
OWNED = """
func text() -> Int {
    var xs = fill(100, "a")
    return xs[3].len()
}
"""


def cases():
    yield LOCAL, "{loc()}", "4"
    for other, call, expected in ((ESCAPE, "{mk().len()}", "100"),
                                  (OWNED, "{text()}", "1")):
        for body in (LOCAL + other, other + LOCAL):
            yield body, call + " {loc()}", expected + " 4"


def check(compiler, root, body, calls, expected):
    src = root / "main.iron"
    src.write_text(body + 'func main() { println("' + calls + '") }\n', encoding="utf-8")
    cmd = [compiler, "build", src]
    subprocess.run(cmd + ["--emit-c", "-o", "out"], check=True, cwd=root)
    code = (root / ".iron-build" / "out.c").read_text(encoding="utf-8")
    local = re.search(r"Iron_loc\([^;{}]*\)\s*\{(.*?)\n\}", code, re.S)
    if not local or not re.search(r"int64_t _v\d+\[100\];", local[1]):
        raise AssertionError((body, local and local[1]))
    subprocess.run(cmd + ["-o", "run.exe"], check=True, cwd=root)
    actual = subprocess.check_output([root / "run.exe"], cwd=root, text=True).strip()
    if actual != expected:
        raise AssertionError((body, actual, expected))


with tempfile.TemporaryDirectory() as tmp:
    for program in cases():
        check(Path(sys.argv[1]).resolve(), Path(tmp), *program)
