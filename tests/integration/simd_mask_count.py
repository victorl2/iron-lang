"""A 64-lane count stays in registers in both x86 clones (#1461)."""
import re
import subprocess
import sys

clang, root = sys.argv[1:]
if "x86-64" not in subprocess.check_output([clang, "--print-targets"], text=True):
    sys.exit(77)
macros = subprocess.check_output([clang, "-dM", "-E", "-x", "c", "-"], input="", text=True)
if "__apple_build_version__" in macros or int(re.search(r"__clang_major__ (\d+)", macros)[1]) < 22:
    sys.exit(77)    # (iron_simd_count walks the lanes there)

source = """
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <iron_simd.h>
typedef unsigned char Bytes __attribute__((ext_vector_type(64), aligned(1)));
int64_t matches(const Bytes *p, unsigned char x) {
    return iron_simd_count(*p == x);
}
"""
for cpu in ("x86-64-v2", "x86-64-v3"):
    assembly = subprocess.run(
        [clang, "--target=x86_64-unknown-linux-gnu", "-march=" + cpu,
         "-ffreestanding", "-O3", "-S", "-I", root + "/src/runtime",
         "-x", "c", "-", "-o", "-"],
        input=source, text=True, check=True, stdout=subprocess.PIPE,
    ).stdout
    if not re.search(r"\bv?pmovmskb\b", assembly) or not re.search(r"\bpopcnt[lq]\b", assembly):
        sys.exit(f"{cpu} did not pack and count the comparison\n{assembly}")
