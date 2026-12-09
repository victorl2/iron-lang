"""Ensure the pointer-result fixture exercises LIR inlining before Clang runs."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ironc, source = map(Path, sys.argv[1:])
helpers = {"pass", "second", "whole", "write", "pick"}
# Function definitions and prototypes start in column zero. Look only at
# statements inside a function body.
call = re.compile(r"\bIron_(\w+)\(")
with tempfile.TemporaryDirectory() as work:
    # The mutating helper takes a var parameter, which LIR does not inline.
    for flags, expected in [(["--debug"], helpers), (["--release"], {"write"})]:
        subprocess.run([ironc, "build", "--emit-c", *flags, source],
                       cwd=work, check=True)
        # The file is named after the binary, which has `.exe` on Windows.
        [emitted_path] = (Path(work) / ".iron-build").glob(source.stem + "*.c")
        emitted = emitted_path.read_text()
        emitted_path.unlink()
        statements = "\n".join(line for line in emitted.splitlines() if line[:1].isspace())
        actual = helpers.intersection(call.findall(statements))
        if actual != expected:
            sys.exit(f"{flags}: expected calls to {sorted(expected)}, got {sorted(actual)}")
