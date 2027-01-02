"""An unobserved cell can go away. Its fields and all visible drops stay."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def run(*args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True, **kw).stdout


src = Path(__file__).resolve().with_suffix(".iron")
ironc = Path(sys.argv[1]).resolve()
expected = "100\n70\n2\nheld 3\nexpired\n2\nsum 11\ndrop 6\ndrop 5\n"
with tempfile.TemporaryDirectory() as d:
    for mode in ("optimized", "skip", "--no-optimize", "--debug"):
        env = os.environ.copy()
        if mode == "skip":
            env["IRON_LIR_SKIP"] = "rcpe"
        binary = Path(d, "local_shared.exe" if os.name == "nt" else "local_shared")
        flags = [mode] if mode.startswith("--") else []
        build = [ironc, "build", "--borrow-check=off", *flags, src, "-o", binary]
        run(*build, "--emit-c", cwd=d, env=env)
        c = Path(d, ".iron-build", "local_shared.c").read_text(encoding="utf-8")
        for name in ("local_sum", "held_sum"):
            body = re.search(r"\bIron_" + name + r"\([^;]*?\) \{(.*?)\n\}", c, re.S)
            if not body or ("iron_rc_alloc" in body[1]) != (mode != "optimized"):
                sys.exit(f"{mode}: wrong allocation in {name}")
            if mode == "optimized" and re.search(r"iron_rc_(retain|release)", body[1]):
                sys.exit(f"{name} still counts the handle")
        run(*build, cwd=d, env=env)
        check = []
        if mode in ("optimized", "skip") and shutil.which("valgrind"):
            check = ["valgrind", "-q", "--error-exitcode=97", "--leak-check=full"]
        output = run(*check, binary, cwd=d)
        if output != expected:
            sys.exit(f"{mode}: unexpected output or drop order\n{output}")
