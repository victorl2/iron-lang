"""Check the actual release JSON scan functions, including stdlib-only accesses."""

import re
import shutil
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
    # Vector loads, filled word loads and slices also check their bounds in
    # runtime macros. Inspect each dispatched clone after Clang expands them.
    objdump = shutil.which("objdump") or shutil.which("llvm-objdump")
    if not objdump:
        sys.exit("objdump or llvm-objdump is required to inspect the native JSON scanner")
    assembly = subprocess.check_output([objdump, "-d", work / "scan"], text=True)

native_functions = {"validate_blocks", "validate_blocks_impl", "validate_inline_containers", "validate_string_bytes", "matching_prefix", "object_string_tail"}
# The replay indexes of repeated containers and spans run inside the CITM and
# Twitter validation loops. `remember` is always emitted; the others are
# checked wherever Clang keeps a copy instead of inlining them.
index_methods = {"jsonvalidatedcontainers_find", "jsonvalidatedcontainers_remember",
                 "jsonvalidatedspans_remember_state", "jsonvalidatedspans_match_span"}
required_index_methods = {"jsonvalidatedcontainers_remember"}
checked = set()
current = None
for line in assembly.splitlines():
    label = re.fullmatch(r"\s*[0-9a-fA-F]+ <([^>]+)>:", line)
    if label:
        symbol = re.fullmatch(r"_?iron__simd_Iron_json_(\w+)_(?:base|\d+)", label[1])
        method = re.fullmatch(r"_?Iron_(\w+)", label[1])
        if symbol and symbol[1] in native_functions:
            current = symbol[1]
        elif method and method[1] in index_methods:
            current = method[1]
        else:
            current = None
        if current:
            checked.add(current)
    elif current and re.search(r"<_?iron_panic_(?:index_oob|view_range)(?:@plt)?>", line):
        sys.exit(f"native bounds panic in {current}: {line.strip()}")
missing = (native_functions | required_index_methods) - checked
if missing:
    sys.exit(f"missing native scanner functions: {sorted(missing)}")

# --report-bounds-checks excludes stdlib modules. Check emitted subscripts
# directly so an unchanged importing application cannot accidentally pass.
# Only functions the program reaches are emitted (#1123).
functions = (
    ("json", ("ascii_stop", "utf8_run", "utf8_width", "string_end",
              "simple_string_tail", "object_string_tail", "plain_hex_quad", "validate_blocks", "validate_blocks_impl", "validate_inline_containers",
              "validate_string_bytes", "reuse_strategy", "validated_match",
              "object_strings_worthwhile", "string_object_depth", "complete_word_atoms", "matching_prefix",
              "restore_span", "flat_string_grammar")),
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
