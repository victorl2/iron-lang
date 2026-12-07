"""Check the actual release JSON scan functions, including stdlib-only accesses."""

import re
import subprocess
import sys
import tempfile
from pathlib import Path


ironc = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    (work / "scan.iron").write_text('import json\nfunc main() { assert(Json.validate("[]"), "valid array") }\n')
    subprocess.run([ironc, "build", "--release", "--emit-c", "scan.iron"], cwd=work, check=True)
    emitted = (work / ".iron-build" / "scan.c").read_text()

# --report-bounds-checks excludes stdlib modules. Check emitted subscripts
# directly so an unchanged importing application cannot accidentally pass.
for name in ("ascii_run", "ascii_stop", "utf8_run", "utf8_width", "string_end",
             "simple_string_tail", "plain_hex_quad", "validate_blocks", "validate_string_bytes"):
    bodies = re.findall(r"\bIron_json_" + name + r"\([^;\n]*\) \{\n(.*?)^\}", emitted, re.M | re.S)
    if not bodies:
        sys.exit(f"missing generated definition for Json.{name}")
    if any("iron_bounds_idx(" in body for body in bodies):
        sys.exit(f"remaining checked subscript in Json.{name}")
