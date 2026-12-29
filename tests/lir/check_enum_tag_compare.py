"""`x == Enum.Unit` is a comparison of two tags in the generated C.

`count` compares payloads lent by the arm of a match with `Tree.Empty`:
no call of the enum's equality, no drop of the variant built for the
comparison, and no hold of the payload in the registry of matches.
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
    # (A function with several entries has its code in `<name>__body`.)
    match = None
    for suffix in ("__body", ""):
        match = match or re.search(r"^\S[^\n;]*\bIron_" + name + suffix + r"\([^;\n]*\) \{\n(.*?)^\}",
                                   emitted, re.M | re.S)
    if not match:
        sys.exit(f"missing generated definition for Iron_{name}")
    return match[1]


count = body("count")
for needle in ("Iron_Tree_eq(", "Iron_Tree_free(", "Iron_Tree_drop(", "iron_match_hold", "iron_match_unhold"):
    if needle in count:
        sys.exit(f"Iron_count still contains {needle}")
# (Tree is kept without a tag: its first child says which variant it is.)
tag = r"\(\(_v\d+\)\.data\.Node\._0 \? Iron_Tree_TAG_Node : Iron_Tree_TAG_Empty\)"
if not re.search(tag + " == " + tag, count) or not re.search(tag + " != " + tag, count):
    sys.exit("Iron_count no longer compares tags")
if "Iron_Name_eq(" not in body("label"):
    sys.exit("Iron_label compares a value with a payload without Iron_Name_eq")
