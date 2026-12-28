"""An index into a [T; N] is checked against the constant N.

The generated C of functions that index a [Float; 5] and a [Bool; 4] does
not read the length field; that of a [Int; <=6] does. An index out of range
stops the program with the length the array has: for a read, a write, an
array in a field, one of Strings, and for a [T; <=N] that holds fewer than N
elements, also behind a generic type.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ironc, source = (Path(p).resolve() for p in sys.argv[1:])


def body(emitted, name):
    match = re.search(r"^\S[^\n;]*\bIron_" + name + r"\([^;\n]*\) \{\n(.*?)^\}", emitted, re.M | re.S)
    if not match:
        sys.exit(f"missing generated definition for Iron_{name}")
    return match[1]


with tempfile.TemporaryDirectory() as work:
    subprocess.run([ironc, "build", "--emit-c", "--release", source], cwd=work, check=True)
    [emitted_path] = (Path(work) / ".iron-build").glob(source.stem + "*.c")
    emitted = emitted_path.read_text()
    for name in ("sum", "scale", "at", "put", "coordinate"):
        if ".len" in body(emitted, name) or "->len" in body(emitted, name):
            sys.exit(f"Iron_{name} reads the length of an array of fixed size")
    if "(int64_t)5" not in body(emitted, "at"):
        sys.exit("Iron_at has no check against 5")
    if "len" not in body(emitted, "third"):
        sys.exit("Iron_third no longer reads the length of a bounded vector")

    for flags in ([], ["--release"], ["--debug"]):
        program = Path(work) / "program"
        subprocess.run([ironc, "build", *flags, source, "-o", program], cwd=work, check=True,
                       stdout=subprocess.DEVNULL)
        for what, index, length in (("read", 5, 5), ("read", -1, 5), ("write", 4, 4), ("field", 3, 3),
                                    ("bounded", 3, 3), ("bounded", 5, 3), ("whole", 6, 6), ("string", 2, 2)):
            run = subprocess.run([program, what, str(index)], capture_output=True, text=True)
            text = run.stdout + run.stderr
            named = re.search(rf"index: {index}\b[^\n]*bound: {length}\n", text)
            if run.returncode == 0 or "out of bounds\n" not in text or not named:
                sys.exit(f"{flags} {what} {index}: expected a stop naming {index} and {length}, got "
                         f"{run.returncode}: {text}")
