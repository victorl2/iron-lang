#!/usr/bin/env python3
"""Generates the Iron project of Blood's compile-scale suite.

    python3 gen_iron.py --scale small|medium|large --out DIR

The project has the shape of the ones Blood's `gen_matrix.py` writes for
Blood, Cargo and Go: the same packages in a chain, the same files, the same
functions with the same constants, the same tests, and one line of Iron for
each line of theirs, so the program prints the same checksum
(`CHECKSUMS`). `gen_matrix.py` is not in this repository; `measure.py`
fetches it for the other arms.

Iron has no package dependencies. A package is a vendored library,
`vendor/pkg_NN/` with its own `iron.toml` and `src/`, and all of them share
one namespace, so:

- a name that Blood writes `pkg_07.entry` is `pkg_07_entry` here, and a
  private function also carries its package's prefix;
- the chain is only in the calls. No manifest says that pkg_08 uses pkg_07.
"""
import argparse
import shutil
from pathlib import Path

MASK64 = (1 << 64) - 1
MASK30 = (1 << 30) - 1
INIT_SEED = 0x123456789ABCDEF0
BASE_BODY_SALT = 100001
BASE_SIG_SALT = 100007

# extra_mod: every helper whose number it divides has nine body lines, not eight.
SCALES = {
    "small": dict(packages=3, files=1, fns=5, tests=17, extra_mod=1),
    "medium": dict(packages=10, files=10, fns=30, tests=10, extra_mod=1),
    "large": dict(packages=50, files=90, fns=21, tests=4, extra_mod=3),
}

# What the program prints, published by Blood for its own project and the
# ones of Cargo and Go, unedited and after each edit of `apply_edit` with
# these salts.
CHECKSUMS = {
    "small": {"base": 15592698432115153403, "body_leaf": 3698663164502768503,
              "body_mid": 16701946525265336683, "sig_mid": 1894759357388921513},
    "medium": {"base": 12515379448214097616, "body_leaf": 11528410383945670352,
               "body_mid": 8303914920341571280, "sig_mid": 12047227495406274480},
    "large": {"base": 10953182600788936536, "body_leaf": 16831149377509820712,
              "body_mid": 11484341796843527000, "sig_mid": 16812750061883726120},
}
EDIT_SALTS = {"body_leaf": 200201, "body_mid": 200301, "sig_mid": 200401}


def pkg(i):
    return f"pkg_{i:02d}"


def lcg_expected(seed):
    v = seed % 65536
    for _ in range(64):
        v = (v * 1664525 + 1013904223) % 65536
    tri = ((seed + 10) * (seed + 11)) // 2
    return (v * 31 + tri * 17) % 65536


def test_name(i, m, packages):
    if m == 0 and i == 0:
        return "root_t0"
    if m == 0 and i == packages // 2:
        return "mid_t0"
    if m == 0 and i == packages - 1:
        return "leaf_t0"
    return f"p{i:02d}_t{m:02d}"


def mixing(i, j, k, n_lines):
    """The body of one helper: eight or nine lines of 64-bit mixing."""
    c1 = (0x9E3779B97F4A7C15 + i * 1000003 + j * 1009 + k * 37) & MASK64
    c2 = (0xBF58476D1CE4E5B9 + i * 919 + j * 53 + k * 13) & MASK64
    c3 = (0x94D049BB133111EB + i * 313 + j * 17 + k * 7) & MASK64
    c4 = 10001 + i * 97 + j * 31 + k
    lines = [
        f"    val a: UInt64 = x + {c1}",
        f"    val b: UInt64 = a ^ (a >> {17 + k % 15})",
        f"    val c: UInt64 = b * {c2}",
        f"    val d: UInt64 = c ^ (c >> {13 + (j + k) % 19})",
        f"    val e: UInt64 = d * {c3}",
        f"    val f: UInt64 = e ^ (e >> 31)",
        f"    val g: UInt64 = f + {c4}",
    ]
    last = "g"
    if n_lines >= 9:
        lines.append(f"    val h: UInt64 = g ^ (g << {5 + (i + k) % 11})")
        last = "h"
    lines.append(f"    return {last} + (x >> 3)")
    return lines


def lcg_functions(p, small):
    """The five functions only the first package has."""
    bodies = [
        (f"func {p}_lcg_step(x: UInt64) -> UInt64", ["return (x * 1664525 + 1013904223) % 65536"]),
        (f"func {p}_lcg_n(seed: UInt64, n: UInt64) -> UInt64", None),
        (f"func {p}_tri(n: UInt64) -> UInt64", ["return (n * (n + 1)) / 2"]),
        (f"func {p}_mix2(a: UInt64, b: UInt64) -> UInt64", ["return (a * 31 + b * 17) % 65536"]),
        (f"pub func {p}_fold_sum(seed: UInt64) -> UInt64",
         [f"return {p}_mix2({p}_lcg_n(seed, 64), {p}_tri(seed + 10))"]),
    ]
    out = []
    for head, body in bodies:
        if body is None:
            out += [head + " {", "    var v: UInt64 = seed % 65536", "    var idx: UInt64 = 0",
                    "    while idx < n {", f"        v = {p}_lcg_step(v)", "        idx = idx + 1", "    }",
                    "    return v", "}"]
        elif small:
            out += [head + " {", "    " + body[0], "}"]
        else:
            out.append(f"{head} {{ {body[0]} }}")
    return out


def sig_def(p, salt, returns="UInt64"):
    value = f"(x & {MASK30}) + {salt}"
    return ["// SIG_DEF_BEGIN", f"pub func {p}_sig_probe(x: UInt64) -> {returns} {{",
            f"    return {value}" if returns == "UInt64" else f"    return {returns}({value})",
            "}", "// SIG_DEF_END"]


def edit_kernel(p, salt=BASE_BODY_SALT):
    return [f"func {p}_edit_kernel(x: UInt64) -> UInt64 {{",
            f"    val salt: UInt64 = {salt} // EDIT_BODY_MARKER",
            "    return x * 6364136223846793005 + salt", "}"]


def tests(i, cfg):
    p = pkg(i)
    out = []
    for m in range(cfg["tests"]):
        seed = i * cfg["tests"] + m + 1
        kernel = f" and ({p}_edit_kernel(0) & 1) == 1" if m == 0 else ""
        out.append(f'test "{test_name(i, m, cfg["packages"])}" '
                   f'{{ assert({p}_fold_sum({seed}) == {lcg_expected(seed)}{kernel}) }}')
    return out


def entry_head(i, mid):
    p, prev = pkg(i), pkg(i - 1)
    call = f"    val sp: UInt64 = {prev}_sig_probe(acc)"
    return [call] if i != mid + 1 else ["    // SIG_CALL_BEGIN", call, "    // SIG_CALL_END"]


def small_package(i, cfg):
    p, mid = pkg(i), cfg["packages"] // 2
    out = [f"// package {p}"]
    if i == 0:
        out += lcg_functions(p, True)
    else:
        out += [f"pub func {p}_fold_sum(seed: UInt64) -> UInt64 {{",
                f"    return {pkg(i - 1)}_fold_sum(seed)", "}"]
    if i == mid:
        out.append("// EDIT_COMMENT_MARKER")
    out += edit_kernel(p)
    for k in (1, 2):
        out += [f"func {p}_w_00_{k:02d}(x: UInt64) -> UInt64 {{", *mixing(i, 0, k, 9), "}"]
    out += sig_def(p, BASE_SIG_SALT + (0 if i == mid else i))[slice(None) if i == mid else slice(1, 4)]
    out.append(f"pub func {p}_entry(x: UInt64) -> UInt64 {{")
    arg = "x"
    if i > 0:
        out += [f"    val acc: UInt64 = {pkg(i - 1)}_entry(x)", *entry_head(i, mid)]
        out.append(f"    val mixed: UInt64 = {p}_w_00_02({p}_w_00_01(acc ^ sp) + {p}_edit_kernel(acc))")
    else:
        out.append(f"    val mixed: UInt64 = {p}_w_00_02({p}_w_00_01(x) + {p}_edit_kernel(x))")
    out += [f"    return mixed ^ {p}_fold_sum((x & 255) + 1)", "}"]
    return [out + tests(i, cfg)]


def package(i, cfg):
    """The files of package i, each a list of lines."""
    p, mid, files, fns = pkg(i), cfg["packages"] // 2, cfg["files"], cfg["fns"]
    result = []
    for j in range(files):
        out = [f"// package {p}"]
        if j == 0:
            if i == mid:
                out.append("// EDIT_COMMENT_MARKER")
            if i == 0:
                out += lcg_functions(p, False)
            else:
                out.append(f"pub func {p}_fold_sum(seed: UInt64) -> UInt64 {{ return {pkg(i - 1)}_fold_sum(seed) }}")
            out += edit_kernel(p)
            if i == mid:
                out += sig_def(p, BASE_SIG_SALT)
            else:
                out.append(f"pub func {p}_sig_probe(x: UInt64) -> UInt64 {{ return (x & {MASK30}) + {BASE_SIG_SALT + i} }}")
        for k in range(1, fns):
            lines = 9 if k % cfg["extra_mod"] == 0 else 8
            out += [f"func {p}_w_{j:02d}_{k:02d}(x: UInt64) -> UInt64 {{", *mixing(i, j, k, lines), "}"]
        out += [f"{'' if j == 0 else 'pub '}func {p}_f_{j:02d}_eval(x: UInt64) -> UInt64 {{",
                "    var acc: UInt64 = x"]
        if j == 0:
            out.append(f"    acc = acc ^ {p}_edit_kernel(x)")
        out += [f"    acc = acc ^ {p}_w_{j:02d}_{k:02d}(acc + {k})" for k in range(1, fns)]
        out += ["    return acc", "}"]
        if j == 0:
            out.append(f"pub func {p}_entry(x: UInt64) -> UInt64 {{")
            if i > 0:
                out += [f"    var acc: UInt64 = {pkg(i - 1)}_entry(x)", *entry_head(i, mid), "    acc = acc ^ sp"]
            else:
                out.append("    var acc: UInt64 = x")
            out += [f"    acc = acc ^ {p}_f_{fj:02d}_eval(acc)" for fj in range(files)]
            out += ["    return acc", "}", *tests(i, cfg)]
        result.append(out)
    return result


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def generate(root, scale):
    """Writes the project and returns its lines, those of the packages only."""
    cfg = SCALES[scale]
    if root.exists():
        shutil.rmtree(root)
    lines = 0
    for i in range(cfg["packages"]):
        base = root / "vendor" / pkg(i)
        write(base / "iron.toml", f'[package]\nname = "{pkg(i)}"\nversion = "0.1.0"\ntype = "lib"\n')
        for j, body in enumerate(small_package(i, cfg) if scale == "small" else package(i, cfg)):
            write(base / "src" / f"f{j:02d}.iron", "\n".join(body) + "\n")
            lines += len(body)
    last = pkg(cfg["packages"] - 1)
    write(root / "iron.toml", '[package]\nname = "app"\nversion = "0.1.0"\ntype = "bin"\n')
    main = ["func main() {", f"    val a: UInt64 = {last}_entry({INIT_SEED})",
            f"    val b: UInt64 = {last}_sig_probe(a)", "    val v: UInt64 = a ^ b", '    println("{v}")', "}"]
    write(root / "src" / "main.iron", "\n".join(main) + "\n")
    return lines + len(main)


def edited_files(root, scale):
    """The files the edits touch: the last package, the middle one and its user."""
    mid, last = SCALES[scale]["packages"] // 2, SCALES[scale]["packages"] - 1
    return {n: root / "vendor" / pkg(i) / "src" / "f00.iron"
            for n, i in (("leaf", last), ("mid", mid), ("user", mid + 1))}


def between(lines, begin, end, new):
    a = next(n for n, line in enumerate(lines) if begin in line)
    b = next(n for n, line in enumerate(lines) if end in line)
    return lines[:a] + new + lines[b + 1:]


def apply_edit(root, scale, edit, salt):
    """Makes one of Blood's edits in a freshly generated or restored project.

    body_leaf, body_mid: one constant in a private function of the last or
    the middle package. sig_mid: `sig_probe` of the middle package returns
    Int64 and its one user converts. sig_mid_break: the same without the
    user, which is an error."""
    files, mid = edited_files(root, scale), SCALES[scale]["packages"] // 2
    where = files["leaf" if edit == "body_leaf" else "mid"]
    lines = where.read_text().split("\n")
    if edit.startswith("body_"):
        n = next(n for n, line in enumerate(lines) if "EDIT_BODY_MARKER" in line)
        lines[n] = f"    val salt: UInt64 = {salt} // EDIT_BODY_MARKER"
    else:
        lines = between(lines, "SIG_DEF_BEGIN", "SIG_DEF_END", sig_def(pkg(mid), salt, "Int64"))
        if edit == "sig_mid":
            user = files["user"].read_text().split("\n")
            user = between(user, "SIG_CALL_BEGIN", "SIG_CALL_END", [
                "    // SIG_CALL_BEGIN", f"    val sp: UInt64 = UInt64({pkg(mid)}_sig_probe(acc))",
                "    // SIG_CALL_END"])
            files["user"].write_text("\n".join(user))
    where.write_text("\n".join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--scale", choices=SCALES, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    print(f"{args.scale}: {generate(args.out, args.scale)} lines in {args.out}")


if __name__ == "__main__":
    main()
