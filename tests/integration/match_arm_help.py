"""Match-arm forms and the alternatives given for each error (#1601, #2074, #2164)."""
from pathlib import Path
import subprocess
import sys
import tempfile


def check(source, *expected):
    path.write_text(source)
    result = subprocess.run([sys.argv[1], "check", path], capture_output=True, text=True)
    assert result.returncode == int(bool(expected)), (source, result.stderr)
    assert result.stderr.count("error[") == int(bool(expected)), (source, result.stderr)
    for phrase in expected:
        assert phrase in result.stderr, result.stderr


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "arm.iron"
    shape = """interface Shape { readonly func area() -> Int }
object Circle impl Shape {
    val r: Int
    readonly func area() -> Int { return 1 }
}
func main() {
    val s: Shape = Circle(1)
"""
    for arm in ['match s { Circle() -> { println("circle") } else -> {} }',
                'val n = match s { Circle() -> 1 else -> 0 }']:
        check(shape + arm + "\n}\n", "E0225", "empty parentheses", "omit", "`_`")
        for pattern in ("Circle", "Circle(_)", "Circle(c)"):
            check(shape + arm.replace("Circle()", pattern) + "\n}\n")

    check("""val FILLED: Int = 3
func describe(status: Int) -> String {
    match status {
        FILLED -> return "filled"
        else -> return "other"
    }
    return "unreachable"
}
""", "E0349", "literal", "`if`", "enum with explicit integer values")

    for arms in ("Ok(v) -> v\n Err(_) -> OS.exit(1)",
                 "Err(_) -> { OS.exit(1) }\n Ok(v) -> v"):
        for binding in ("n", "n: Int"):
            check("import os\nfunc main() {\n val " + binding +
                  ' = match "12".to_int() {\n ' + arms + '\n }\n println("{n}")\n}\n',
                  "E0388", "`return`", "`expect`")
    check("""import os
func main() {
    val n = match "12".to_int() {
        Ok(v) -> v
        Err(_) -> abs(OS.exit(1))
    }
}
""", "E0388", "statement of its own")
