"""Check the arm64 lowering even on a host that cannot run it (#3551)."""
import re
import subprocess
import sys

clang, root = sys.argv[1:]
targets = subprocess.check_output([clang, "--print-targets"], text=True)
if "aarch64" not in targets:
    sys.exit(77)

# A call on the taken branch makes the mask live across the branch.
source = """
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <iron_simd.h>
extern void escape(void);
"""
for n in (32, 64):
    source += f"""
typedef signed char V{n} __attribute__((ext_vector_type({n}), aligned(1)));
uint64_t bits{n}(V{n} x) {{ return iron_simd_bits((x == 12) | (x == 22)); }}
uint64_t both{n}(V{n} x) {{
    __auto_type mask = (x == 12) | (x == 22);
    if (!iron_simd_any(mask)) return 0;
    escape();
    return iron_simd_bits(mask);
}}
"""
    for op in ("any", "all", "none"):
        source += f"bool {op}{n}(V{n} x) {{ return iron_simd_{op}((x == 12) | (x == 22)); }}\n"

assembly = subprocess.run(
    [clang, "--target=aarch64-none-elf", "-ffreestanding", "-O3", "-S",
     "-I", root + "/src/runtime", "-x", "c", "-", "-o", "-"],
    input=source, text=True, check=True, stdout=subprocess.PIPE,
).stdout
for n in (32, 64):
    for op in ("any", "all", "none", "bits", "both"):
        name = f"{op}{n}"
        body = assembly.split(f"\n{name}:", 1)[1].split(".Lfunc_end", 1)[0]
        # Packing each register separately takes three additions per register.
        # Expanding a packed mask again takes a move for each byte.
        limit = (3 if n == 32 else 4) if op in ("bits", "both") else 0
        if (len(re.findall(r"\baddp\b", body)) > limit or
                len(re.findall(r"\bumov\b", body)) > 2):
            sys.exit(f"{name} packs the mask in parts\n{body}")
