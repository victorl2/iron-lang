#!/usr/bin/env python3
"""Check every method of the raylib binding against its C shim.

src/stdlib/raylib.iron declares each binding method with an empty body and
the compiler calls `Iron_<type>_<method>` for it, passing the receiver as
the first argument unless the method is a `static func` or the type is one
of the namespaces the compiler lists (k_no_self_prefixes in
src/hir/hir_lower.c, read from there). An object without fields that is not
in that list still gets a receiver, an empty value, which takes an argument
place on Windows (#1923). A parameter of a `nocopy` type is passed by
address. The generated C carries its own prototype for the callee, so
nothing in a build compares that prototype with the definition in
src/stdlib/iron_raylib.c: a shim written with the wrong parameters links
and then reads its arguments from the wrong registers. This script makes
the comparison: for each method it derives the parameter list the compiler
will pass and compares it, parameter by parameter, with the prototype in
src/stdlib/iron_raylib.h.

With --emitted FILE.c it instead takes the prototypes the compiler wrote
into a generated C file (ironc build --emit-c) and compares each
`Iron_<type>_<method>` among them with the header: the same check with the
compiler's own output as the source of truth, for the methods that one
program uses.

Usage: check_shim_abi.py <repo-root> [--emitted FILE.c]
Exit status 0 when every method matches, 1 otherwise.
"""
import re
import sys
from pathlib import Path

PRIMS = {
    "Int": "int64_t", "Int8": "int8_t", "Int16": "int16_t", "Int32": "int32_t",
    "Int64": "int64_t", "UInt": "uint64_t", "UInt8": "uint8_t", "UInt16": "uint16_t",
    "UInt32": "uint32_t", "UInt64": "uint64_t", "Float": "double", "Float32": "float",
    "Float64": "double", "Bool": "bool", "String": "Iron_String",
}


def strip_comments(text):
    return re.sub(r"--[^\n]*", "", text)


def split_top(s, sep=","):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch in "([<":
            depth += 1
        elif ch in ")]>":
            depth -= 1
        if ch == sep and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return [p.strip() for p in out]


def parse_iron(path):
    text = strip_comments(path.read_text())
    fields = {}     # object name -> number of fields
    nocopy = set(re.findall(r"^(?:threadsafe\s+)?nocopy\s+object\s+(\w+)", text, re.M))
    enums = set(re.findall(r"^\s*enum\s+(\w+)", text, re.M))
    for m in re.finditer(r"^(?:(?:threadsafe|nocopy)\s+)*object\s+(\w+)\s*\{(.*?)\}", text, re.M | re.S):
        fields[m.group(1)] = len(re.findall(r"\b(?:val|var)\s+\w+\s*:", m.group(2)))
    methods = []
    for m in re.finditer(r"^patch\s+object\s+(\w+)\s*\{(.*?)^\}", text, re.M | re.S):
        obj, body = m.group(1), m.group(2)
        for f in re.finditer(r"(static\s+)?func\s+(\w+)\s*"
                             # The parameters, a function type's own among them.
                             r"\(([^(){}]*(?:\([^()]*\)[^(){}]*)*)\)\s*(?:->\s*([^{]+?))?\s*\{\s*\}", body, re.S):
            params = []
            for p in split_top(f.group(3)):
                name, _, ty = p.partition(":")
                params.append((name.strip(), ty.strip()))
            methods.append((obj, f.group(2), params, (f.group(4) or "").strip(), bool(f.group(1))))
    return fields, enums, methods, nocopy


def c_type(ty, fields, enums):
    """The C spelling the compiler emits for an Iron type, normalised."""
    ty = ty.strip()
    if ty in PRIMS:
        return PRIMS[ty]
    if ty in enums:
        return "enum:" + ty
    if ty.startswith("[") and ty.endswith("]"):
        inner = c_type(ty[1:-1], fields, enums)
        return "Iron_List_" + inner.replace("struct ", "").replace("enum:", "Iron_")
    if ty.startswith("("):
        return "tuple"
    if ty.startswith("func") or "->" in ty:
        return "closure"
    if ty in fields:
        return "struct Iron_" + ty
    return "?" + ty


def norm_c(ty):
    ty = re.sub(r"\bconst\b", "", ty).strip()
    ty = re.sub(r"\s+", " ", ty)
    m = re.fullmatch(r"(?:struct )?(Iron_\w+)( ?\*)?", ty)
    if m and not m.group(1).startswith(("Iron_List_", "Iron_String", "Iron_Closure", "Iron_Tuple")):
        return "struct " + m.group(1) + (" *" if m.group(2) else "")
    return ty


def no_receiver_objects(root):
    """The lower-case names of the objects whose methods take no receiver."""
    text = (root / "src/hir/hir_lower.c").read_text()
    m = re.search(r"k_no_self_prefixes\[\]\s*=\s*\{(.*?)NULL", text, re.S)
    if not m:
        sys.exit("check_shim_abi: k_no_self_prefixes not found in src/hir/hir_lower.c")
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    return {name.rstrip("_") for name in re.findall(r'"(\w+)"', body)}


def parse_header(path):
    text = re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    protos = {}
    for m in re.finditer(r"([\w\s\*]+?)\b(Iron_[a-z0-9_]+)\s*\(([^;{]*?)\)\s*;", text, re.S):
        ret, name, params = m.group(1).strip(), m.group(2), m.group(3).strip()
        plist = []
        if params and params != "void":
            for p in split_top(params):
                p = re.sub(r"\s+", " ", p)
                pm = re.fullmatch(r"(.*?)(\w+)", p)
                plist.append(norm_c(pm.group(1).strip() if pm else p))
        protos[name] = (norm_c(ret.split("\n")[-1].strip()), plist)
    return protos


def compatible(expected, actual, enums):
    if expected == actual:
        return True
    if expected.startswith("enum:"):
        # An enum is passed as its 32-bit value or as the generated type.
        return actual in ("int32_t", "uint32_t", "int", "struct Iron_" + expected[5:])
    if expected in ("tuple", "closure") or expected.startswith("?"):
        return True     # shapes this script does not model
    if expected.startswith("Iron_List_"):
        return actual.startswith("Iron_List_")
    return False


def check_emitted(root, emitted):
    protos = parse_header(root / "src/stdlib/iron_raylib.h")
    text = Path(emitted).read_text()
    bad, checked = [], 0
    for m in re.finditer(r"^([A-Za-z_][\w ]*?[ \*]+)(Iron_[a-z0-9_]+)\(([^;{=]*)\);$", text, re.M):
        ret, name, params = m.group(1).strip(), m.group(2), m.group(3).strip()
        if name not in protos:
            continue
        checked += 1
        got = []
        if params and params != "void":
            for p in split_top(params):
                pm = re.fullmatch(r"(.*?)(\w+)", re.sub(r"\s+", " ", p))
                got.append(norm_c(pm.group(1).strip() if pm else p))
        want_ret, want = protos[name]

        def same(a, b):
            a, b = a.replace(" ", ""), b.replace(" ", "")
            if a == b:
                return True
            ints = ("int32_t", "uint32_t", "int")
            # An Iron enum is a 32-bit integer on the C side.
            return (a.startswith("structIron_") and b in ints) or (a in ints and b in ints)

        if len(got) != len(want) or not all(same(g, w) for g, w in zip(got, want)):
            bad.append("%s: the compiler calls it with (%s) but iron_raylib.h declares (%s)" % (
                name, ", ".join(got) or "void", ", ".join(want) or "void"))
        elif not same(norm_c(ret), want_ret):
            bad.append("%s: the compiler expects it to return %s but iron_raylib.h declares %s" % (
                name, norm_c(ret), want_ret))
    for line in bad:
        print("MISMATCH " + line)
    print("%d emitted prototypes checked, %d mismatched" % (checked, len(bad)))
    return 1 if bad else 0


def main():
    root = Path(sys.argv[1])
    if len(sys.argv) == 4 and sys.argv[2] == "--emitted":
        return check_emitted(root, sys.argv[3])
    fields, enums, methods, nocopy = parse_iron(root / "src/stdlib/raylib.iron")
    protos = parse_header(root / "src/stdlib/iron_raylib.h")
    namespaces = no_receiver_objects(root)
    bad, checked, missing = [], 0, []
    for obj, name, params, ret, static in methods:
        sym = "Iron_%s_%s" % (obj.lower(), name)
        if sym not in protos:
            missing.append(sym)
            continue
        checked += 1
        expected = []
        if obj.lower() not in namespaces and not static:
            expected.append("struct Iron_" + obj)
        for _, t in params:
            ct = c_type(t, fields, enums)
            expected.append(ct + " *" if t in nocopy else ct)
        actual = protos[sym][1]
        if len(expected) != len(actual):
            bad.append("%s.%s: the compiler passes %d argument(s) (%s) but %s takes %d (%s)" % (
                obj, name, len(expected), ", ".join(expected) or "none", sym,
                len(actual), ", ".join(actual) or "none"))
            continue
        for i, (e, a) in enumerate(zip(expected, actual)):
            if not compatible(e, a, enums):
                bad.append("%s.%s: argument %d is passed as %s but %s takes %s" % (
                    obj, name, i + 1, e, sym, a))
        if ret and not ret.startswith("Result") and not ret.endswith("?"):
            e, a = c_type(ret, fields, enums), protos[sym][0]
            if not compatible(e, a, enums):
                bad.append("%s.%s: returns %s but %s returns %s" % (obj, name, e, sym, a))
        elif not ret and protos[sym][0] != "void":
            bad.append("%s.%s: returns nothing but %s returns %s" % (obj, name, sym, protos[sym][0]))
    for line in bad:
        print("MISMATCH " + line)
    for sym in missing:
        print("NO PROTOTYPE " + sym)
    print("%d methods checked, %d mismatched, %d without a prototype in iron_raylib.h" % (
        checked, len(bad), len(missing)))
    return 1 if bad or missing else 0


if __name__ == "__main__":
    sys.exit(main())
