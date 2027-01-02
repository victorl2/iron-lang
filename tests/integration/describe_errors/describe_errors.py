#!/usr/bin/env python3
"""Each module of the standard library turns its error into one line of text
(#2099, docs/failure-convention.md).

Every `enum XError` of src/stdlib has a `static func describe...(e: XError)
-> String`, and modules.iron and tests/raylib/nowindow/describe.iron have
each variant of the ones that only tell them apart by a `match`. modules.iron
must print modules.expected.

  describe_errors.py IRONC
"""
import difflib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]

# What the core types report is in no module; `ml` has MlError.to_string.
NO_MODULE = {"ParseError", "RangeError"}
# Written with their modules, which have their own tests of the text.
TESTED = {"CompressError", "CsvError", "DbError", "ImageError", "JsonError", "JsonDecodeError", "RegexError"}


def main():
    ironc = Path(sys.argv[1]).resolve()
    library = "\n".join(p.read_text() for p in sorted((ROOT / "src/stdlib").glob("*.iron")))
    shown = (HERE / "modules.iron").read_text() + (ROOT / "tests/raylib/nowindow/describe.iron").read_text()
    wrong = []
    enums = re.findall(r"^enum (\w+Error) \{\n(.*?)^\}", library, re.S | re.M)
    for name, body in enums:
        if name in NO_MODULE:
            continue
        if not re.search(r"static func describe\w*\(\w+: %s\) -> String" % name, library):
            wrong.append(f"{name}: no module has a describe function for it")
        if name in TESTED:
            continue
        for variant in re.findall(r"^    ([A-Z]\w*)", body, re.M):
            if f"{name}.{variant}" not in shown:
                wrong.append(f"{name}.{variant}: in neither program")
    if len(enums) < 20:
        wrong.append(f"only {len(enums)} error enums found in src/stdlib")

    with tempfile.TemporaryDirectory() as work:
        shutil.copy(HERE / "modules.iron", work)
        built = subprocess.run([ironc, "build", "modules.iron"], cwd=work, capture_output=True, text=True)
        if built.returncode != 0:
            sys.exit(f"modules.iron does not build\n{built.stdout}{built.stderr}")
        ran = subprocess.run([Path(work) / "modules"], cwd=work, capture_output=True, text=True)
    if ran.returncode != 0:
        wrong.append(f"modules ended with {ran.returncode}: {ran.stderr}")
    expected = (HERE / "modules.expected").read_text()
    wrong += difflib.unified_diff(expected.splitlines(), ran.stdout.splitlines(), "modules.expected", "printed", lineterm="")
    if wrong:
        sys.exit("\n".join(wrong))
    print(f"describe errors OK: {len(enums)} error enums, {len(expected.splitlines())} lines")


if __name__ == "__main__":
    main()
