"""The cells of a recursive enum in the generated C.

`<Enum>_cell` gives a variant without payload its constant cell, the drop
and the copy leave such a cell alone, and `build`, whose children are
results of calls, has each child returned in its cell.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ironc, source = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory() as work:
    subprocess.run([ironc, "build", "--emit-c", "--release", source], cwd=work, check=True)
    [emitted_path] = (Path(work) / ".iron-build").glob(source.stem + "*.c")
    emitted = emitted_path.read_text()


def body(name):
    match = re.search(r"^\S[^\n;]*\b" + name + r"\([^;\n]*\) \{\n(.*?)^\}", emitted, re.M | re.S)
    if not match:
        sys.exit(f"missing generated definition for {name}")
    return match[1]


cell = body("Iron_Tree_cell")
if "case Iron_Tree_TAG_Empty:" not in cell or "iron_unit_cell(" not in cell:
    sys.exit("Iron_Tree_cell allocates a cell for Tree.Empty")
if "TAG_Node" in cell:
    sys.exit("Iron_Tree_cell takes a constant cell for a variant with payloads")
for name in ("Iron_Tree_free", "Iron_Tree_cell_free", "Iron_Tree_copied"):
    if body(name).count("iron_is_unit_cell(") != 2:
        sys.exit(f"{name} does not look for constant cells in both children")
# `build` is one body with two entries: its own name, and the one that returns
# the result in its cell, which is the one its children are made by.
steps = re.findall(r"\*__box_\d+_\d+ = (Iron_build\w*)\(", body("Iron_build__body"))
if steps != ["Iron_build__cell", "Iron_build__cell"]:
    sys.exit(f"Iron_build does not have each child made in its cell: {steps}")
if "return Iron_Tree_cell(Iron_build__body(" not in body("Iron_build__cell"):
    sys.exit("Iron_build__cell does not return the result in a cell")
if "return Iron_build__body(" not in body("Iron_build"):
    sys.exit("Iron_build does not run the shared body")
print("check_recursive_enum_cells OK")
