"""A qualifier on an implementor gets one error and a usable spelling (#1600)."""
from pathlib import Path
import subprocess
import sys
import tempfile


HEAD = """interface Sh { readonly func area() -> Int }
object Sq impl Sh {
    val side: Int
    readonly func area() -> Int { return 1 }
}
func main() {
    val s: Sh = Sq(1)
    match s {
"""
with tempfile.TemporaryDirectory() as d:
    path = Path(d) / "arm.iron"
    for pattern, body in [('Sq(c)', 'println("{c.side}")'), ('Sq(_)', ''), ('Sq', '')]:
        for fallback in ('    else -> {}\n', ''):
            arm = f'        {pattern} -> {{ {body} }}\n' + fallback + '    }\n}\n'
            path.write_text(HEAD + arm.replace(pattern, "Sh." + pattern))
            r = subprocess.run([sys.argv[1], "check", path], text=True, capture_output=True)
            assert r.returncode == 1 and r.stderr.count("error[") == 1, r.stderr
            assert "error[E0228]" in r.stderr and f"write `{pattern}`" in r.stderr, r.stderr
            path.write_text(HEAD + arm)
            subprocess.run([sys.argv[1], "check", path], check=True)
    path.write_text("enum E { Sq }\n" + HEAD + '    E.Sq -> {}\n    else -> {}\n    }\n}\n')
    assert subprocess.run([sys.argv[1], "check", path], capture_output=True).returncode == 1
