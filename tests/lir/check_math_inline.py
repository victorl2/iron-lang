"""Math.sqrt, Math.floor and Math.ceil are no calls into the runtime.

A loop that takes a square root is compiled with the runtime's headers: its
object must not refer to the runtime's function, and the function must still
be there for a program that takes its address.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ironc, source_dir = map(Path, sys.argv[1:])
toolchain = subprocess.run([ironc, "toolchain", "path"], capture_output=True, text=True, check=True)
clang = Path(toolchain.stdout.strip()) / "bin" / "clang"
PROGRAM = """
#include "stdlib/iron_math.h"
double norm(const double *v, int n) {
    double s = 0;
    for (int i = 0; i < n; i++) s += Iron_math_sqrt(v[i]) + Iron_math_floor(v[i]) + Iron_math_ceil(v[i]);
    return s;
}
"""
ADDRESS = """
#include "stdlib/iron_math.h"
double (*root(void))(double) { return Iron_math_sqrt; }
"""
with tempfile.TemporaryDirectory() as work:
    def symbols(text, *flags):
        c = Path(work) / "t.c"
        o = Path(work) / "t.ll"
        c.write_text(text)
        subprocess.run([clang, "-std=gnu17", "-ffp-contract=off", *flags, "-I", source_dir, "-S", "-emit-llvm",
                        c, "-o", o], check=True)
        return o.read_text()
    code = symbols(PROGRAM, "-O2")
    if "@Iron_math_" in code:
        sys.exit("a loop still calls the runtime for sqrt, floor or ceil")
    if "llvm.sqrt" not in code:
        sys.exit("Math.sqrt is not the square root instruction")
    if "@Iron_math_sqrt" not in symbols(ADDRESS, "-O2"):
        sys.exit("the address of Math.sqrt is not the runtime's function")
