"""Check the actual release JSON scan functions, including stdlib-only accesses."""

import re
import subprocess
import sys
import tempfile
from pathlib import Path


ironc = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "scan.iron").write_text(
        'import json\n'
        'func sum(input: Bytes) -> Int {\n'
        '    var i = 0\n'
        '    var result = 0\n'
        '    while i < input.len() {\n'
        '        result += Int(input[i])\n'
        '        i += 1\n'
        '    }\n'
        '    return result\n'
        '}\n'
        'func main() { assert(Json.validate("[]") and sum("abc".bytes()) == 294, "valid") }\n'
    )
    # Keep the generated C and require its optimization mode to match the
    # executable. The application loop has one ordinary, provable subscript.
    for flags in ([], ["--emit-c"]):
        run = subprocess.run([ironc, "build", "--release", "--report-bounds-checks", *flags, "scan.iron"],
                             cwd=work, capture_output=True, text=True)
        if run.returncode or "--report-bounds-checks: 0 bounds checks left" not in run.stderr:
            sys.exit(run.stderr)
    emitted = (work / ".iron-build" / "scan.c").read_text()

# --report-bounds-checks excludes stdlib modules. Check emitted subscripts
# directly so an unchanged importing application cannot accidentally pass.
functions = (
    ("json", ("ascii_run", "ascii_stop", "utf8_run", "utf8_width", "string_end",
              "simple_string_tail", "plain_hex_quad", "validate_blocks", "validate_blocks_impl",
              "validate_string_bytes", "reuse_strategy", "validated_match",
              "object_strings_worthwhile", "string_object_depth", "complete_word_atoms")),
    ("jsonvalidatedcontainers", ("find", "remember")),
    ("jsonvalidatedspans", ("remember_state", "match_span")),
)
for receiver, methods in functions:
    for name in methods:
        symbol = f"Iron_{receiver}_{name}"
        bodies = re.findall(r"\b" + symbol + r"\([^;\n]*\) \{\n(.*?)^\}", emitted, re.M | re.S)
        if not bodies:
            sys.exit(f"missing generated definition for {symbol}")
        if any("iron_bounds_idx(" in body or "iron_panic_index_oob(" in body for body in bodies):
            sys.exit(f"remaining checked subscript in {symbol}")
