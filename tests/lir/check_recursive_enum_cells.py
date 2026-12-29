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
# Tree is kept without a tag: its first child says which variant it is.
if re.search(r"^struct Iron_Tree \{[^}]*\btag;", emitted, re.M):
    sys.exit("Iron_Tree has a tag")
if "== Iron_Tree_TAG_Empty && IRON_ZERO_CELL_FITS(Iron_Tree)) return (Iron_Tree *)iron_unit_cell(0);" not in cell:
    sys.exit("Iron_Tree_cell allocates a cell for Tree.Empty")
if cell.count("iron_unit_cell(") != 1:
    sys.exit("Iron_Tree_cell takes a constant cell for a variant with payloads")
# Op has many variants without payload, and a tag.
op = body("Iron_Op_cell")
if "case Iron_Op_TAG_A0:" not in op or "iron_unit_cell(" not in op:
    sys.exit("Iron_Op_cell allocates a cell for Op.A0")
if "TAG_Pair" in op:
    sys.exit("Iron_Op_cell takes a constant cell for a variant with payloads")
for name in ("Iron_Tree_free", "Iron_Tree_cell_free", "Iron_Tree_copied"):
    if body(name).count("iron_is_unit_cell(") != 2:
        sys.exit(f"{name} does not look for constant cells in both children")
# `build` and `nodes` are bodies with an entry for each way they are called:
# `build` returns a child in its cell, `nodes` is given the cell of a child.
steps = re.findall(r"\*__box_\d+_\d+ = (Iron_build\w*)\(", body("Iron_build__body"))
if steps != ["Iron_build__cell", "Iron_build__cell"]:
    sys.exit(f"Iron_build does not have each child made in its cell: {steps}")
if "return Iron_Tree_cell(Iron_build__body(" not in body("Iron_build__cell"):
    sys.exit("Iron_build__cell does not return the result in a cell")
if "return Iron_build__body(" not in body("Iron_build"):
    sys.exit("Iron_build does not run the shared body")
if len(re.findall(r"\bIron_nodes__at1\(__at_\d+\)", body("Iron_nodes__body"))) != 2:
    sys.exit("Iron_nodes copies the children it calls itself with")
if not re.search(r"return Iron_nodes__body\(\*_v\d+\);", body("Iron_nodes__at1")):
    sys.exit("Iron_nodes__at1 does not read the cell when it starts")
# A release may run between the read of the child and the call: by value.
if "__at1(" in body("Iron_nodes_after"):
    sys.exit("Iron_nodes_after gives a cell that may have been released")
print("check_recursive_enum_cells OK")
