"""A var argument carries its generation only to a callee that may need it.

`count` passes a block local to a var parameter that no pointer is made
from: its loop needs no runtime scope and hands no generations. `kept`
passes one to a parameter that is passed on to a callee keeping a pointer
to it: its loop keeps its scope and hands the generation over.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ironc, source = map(Path, sys.argv[1:])


def body(emitted, name):
    match = re.search(r"^\S[^\n;]*\bIron_" + name + r"\([^;\n]*\) \{\n(.*?)^\}", emitted, re.M | re.S)
    if not match:
        sys.exit(f"missing generated definition for Iron_{name}")
    return match[1]


with tempfile.TemporaryDirectory() as work:
    for flags in (["--release"], ["--debug"]):
        subprocess.run([ironc, "build", "--emit-c", *flags, source], cwd=work, check=True)
        [emitted_path] = (Path(work) / ".iron-build").glob(source.stem + "*.c")
        emitted = emitted_path.read_text()
        emitted_path.unlink()
        count = body(emitted, "count")
        for needle in ("iron_stack_enter", "iron_stk.var_gens = _vgen"):
            if needle in count:
                sys.exit(f"{flags}: Iron_count still contains {needle}")
        kept = body(emitted, "kept")
        for needle in ("iron_stack_enter", "iron_stk.var_gens = _vgen"):
            if needle not in kept:
                sys.exit(f"{flags}: Iron_kept lost {needle}")
        if "iron_stk.var_gens = _vgen" not in body(emitted, "pass_on"):
            sys.exit(f"{flags}: Iron_pass_on no longer hands keep its generation")
