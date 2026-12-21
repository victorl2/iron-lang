#!/usr/bin/env python3
"""Cut the hero's C and assembly excerpts out of real compiler output.

    hero_excerpts.py subset_sum.c main.asm kernel.asm [OUT_DIR]

The three inputs come from docs/examples/native_subset_sum.iron (see
content/hero/README.md). Writes content/hero/subset_sum.c.txt,
subset_sum.asm.txt and marks.json, the line numbers each highlight of the
hero marks in those two files; into OUT_DIR instead when it is given, which
is how scripts/check_site_release.py compares them with the release's output.
"""
import json
import re
import sys
from pathlib import Path

OUT = Path(__file__).resolve().parent.parent / "content" / "hero"


def first(lines, test, start=0):
    return next(i for i in range(start, len(lines)) if test(lines[i]))


def numbered(lines, test):
    return [i + 1 for i, line in enumerate(lines) if test(line)]


def c_excerpt(source):
    c = source.split("\n")
    items = c[first(c, lambda l: l.startswith("static const uint8_t Iron_g_SUMS__items"))]
    head, body = items.split("{", 1)
    values = [v.strip() for v in body.rsplit("}", 1)[0].split(",")]
    assert len(values) == 64, len(values)
    table = [
        f"{head}{{ {', '.join(values[:3])}, /* 61 more */ }};",
        c[first(c, lambda l: l.startswith("static const Iron_List_uint8_t Iron_g_SUMS"))],
    ]
    # The AVX2 copy of the kernel: its target attribute and its body, without
    # the block label and the source-position lines.
    clone = first(c, lambda l: l.startswith("#define Iron_count_exact iron__simd_Iron_count_exact_2"))
    attribute = c[first(c, lambda l: l.startswith("#define IRON_SIMD_CLONE"), clone)]
    start = first(c, lambda l: l.startswith("IRON_SIMD_CLONE int64_t Iron_count_exact"), clone)
    end = first(c, lambda l: l == "}", start)
    kernel = [attribute, c[start]] + [
        l for l in c[start + 1:end] if not l.startswith("#") and not re.fullmatch(r"\w+:;", l)
    ] + ["}"]
    start = first(c, lambda l: "/* fused loop" in l)
    end = first(c, lambda l: l == "    }", start)
    fused = [l[4:] for l in c[start:end + 1]]
    out = table + [""] + kernel + [""] + fused
    loop = first(out, lambda l: l.lstrip().startswith("for ("))
    marks = {
        "comptime": [1, 2],
        "simd": numbered(out, lambda l: "iron_t_simd_" in l or "iron_simd_bits" in l or "iron_popcount" in l),
        "fused": list(range(loop + 1, first(out, lambda l: l == "    }", loop) + 2)),
    }
    return out, marks


def instructions(listing):
    """objdump lines as 'address:  instruction', without the leading indent."""
    return [re.sub(r"^\s+", "", l).replace("\t", "  ").rstrip() for l in listing.split("\n")]


# Stands for the instructions between the table load and the fused loop.
ELIDED = "..."


def asm_excerpt(main, kernel):
    k = instructions(kernel)
    start = first(k, lambda l: "vmovd" in l)
    end = first(k, lambda l: "popcnt" in l, start)
    m = instructions(main)
    table = first(m, lambda l: "<Iron_g_SUMS__items>" in l)
    # The fused loop: its counter steps by `inc` and stops at the table's 64
    # entries. It starts at the `xor` that clears the counter, just before the
    # `jmp` into the loop, and ends at the `jmp` back after its two calls.
    head = next(i for i in range(table + 1, len(m) - 1)
                if re.search(r":\s+inc\s", m[i]) and re.search(r":\s+cmp\s+\w+,0x40$", m[i + 1]))
    loop = next(i for i in range(head - 1, max(table, head - 5), -1) if re.search(r":\s+xor\s", m[i]))
    calls = [i for i in range(head, len(m)) if re.search(r"call\s+QWORD PTR", m[i])]
    assert len(calls) >= 2, calls
    end_loop = first(m, lambda l: re.search(r":\s+jmp\s", l) is not None, calls[1])
    # The table is loaded either just before the loop (v8.0.0-alpha) or well
    # before it (v9.0.0-alpha pins and copies it first): what lies between is
    # not part of the loop and is elided.
    between = [ELIDED] if loop > table + 1 else []
    out = (["iron__simd_Iron_count_exact_2:"] + k[start:end + 1] + ["", "Iron_main:", m[table]] + between
           + m[loop:end_loop + 1])
    head = first(out, lambda l: re.search(r":\s+inc\s", l) is not None)
    marks = {
        "comptime": numbered(out, lambda l: "<Iron_g_SUMS__items>" in l or re.search(r"cmp\s+\w+,0x40$", l) is not None),
        "simd": list(range(2, end - start + 3)),
        "fused": list(range(head + 1, len(out) + 1)),
    }
    return out, marks


def main():
    global OUT
    if len(sys.argv) > 4:
        OUT = Path(sys.argv[4])
    c_path, main_path, kernel_path = (Path(p).read_text(encoding="utf-8") for p in sys.argv[1:4])
    c, c_marks = c_excerpt(c_path)
    asm, asm_marks = asm_excerpt(main_path, kernel_path)
    for marks in (c_marks, asm_marks):
        assert all(marks.values()), marks
    (OUT / "subset_sum.c.txt").write_text("\n".join(c) + "\n", encoding="utf-8")
    (OUT / "subset_sum.asm.txt").write_text("\n".join(asm) + "\n", encoding="utf-8")
    (OUT / "marks.json").write_text(json.dumps({"c": c_marks, "asm": asm_marks}, indent=2) + "\n", encoding="utf-8")
    print(f"C: {len(c)} lines {c_marks}\nassembly: {len(asm)} lines {asm_marks}")


if __name__ == "__main__":
    main()
