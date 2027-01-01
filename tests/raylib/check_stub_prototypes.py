#!/usr/bin/env python3
"""Every raylib stub is called with the signature its C shim has (#1923).

The generated C never includes iron_raylib.h: it declares each shim from
the stub in src/stdlib/raylib.iron, and the C compiler never sees the two
declarations together. A stub declared with String over a shim written
with `const char *`, or a shim without the receiver the stub passes, links
and then reads its arguments from the wrong places.

check_shim_abi.py derives what the compiler passes from the stubs. This
asks the compiler: it builds a program that names every function of every
object in raylib.iron, takes the prototypes ironc emits for it, and
compares each with the prototype in iron_raylib.h: same return type, same
parameter types in the same order. A stub without a shim prototype, and a
shim prototype without a stub, fail too.

Usage: check_stub_prototypes.py IRONC REPO_ROOT
"""
import os
import re
import subprocess
import sys
import tempfile

# Objects whose functions are called through the type's name: they take no
# receiver at the C boundary (k_no_self_prefixes in src/hir/hir_lower.c).
# The others are called on a value of their type, `static` functions apart.
NAMESPACES = {"Window", "Audio", "Files", "Random", "Text", "Draw", "Keyboard",
              "Mouse", "Gamepad", "Touch", "Gestures", "RMath"}


def stubs(source):
    """(object, function, [parameter declarations], static, stub) for every
    function; one written in Iron is not a stub, but is what calls the private
    stubs."""
    found = []
    obj = None
    lines = [re.sub(r"\s--.*$", "", line) for line in source.split("\n")]
    i = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        m = re.match(r"^(?:patch |threadsafe |nocopy )*object (\w+)", line)
        if m:
            obj = m.group(1)
            continue
        if line.startswith("}"):
            obj = None
            continue
        m = re.match(r"^\s+(readonly |static )?func (\w+)\(", line)
        if not m or obj is None:
            continue
        text = line
        while not text.rstrip().endswith(("}", "{")):
            text += " " + lines[i].strip()
            i += 1
        start = text.index("(", m.start()) + 1
        depth, end = 1, start
        while depth:
            depth += {"(": 1, "[": 1, ")": -1, "]": -1}.get(text[end], 0)
            end += 1
        params, cur, depth = [], "", 0
        for ch in text[start:end - 1]:
            depth += {"(": 1, "[": 1, ")": -1, "]": -1}.get(ch, 0)
            if ch == "," and depth == 0:
                params.append(cur.strip())
                cur = ""
            else:
                cur += ch
        if cur.strip():
            params.append(cur.strip())
        found.append((obj, m.group(2), params, m.group(1) == "static ",
                      text.rstrip().endswith("{}")))
    return found


def probe_program(found):
    out = ["import raylib", ""]
    # A program cannot name what starts with `_`.
    public = [f[:4] for f in found if not f[1].startswith("_")]
    for n, (obj, name, params, static) in enumerate(public):
        args = ", ".join(p.split(":")[0].strip() for p in params)
        if static or obj in NAMESPACES:
            decl, call = params, f"{obj}.{name}({args})"
        else:
            decl, call = [f"probe_self: {obj}"] + params, f"probe_self.{name}({args})"
        out.append(f"func probe_{n}({', '.join(decl)}) {{\n    {call}\n}}")
    # A function that is named is kept, and with it the stub it calls.
    out.append("func main() -> Int32 {")
    out += [f"    val f{n} = probe_{n}" for n in range(len(public))]
    out += ["    return Int32(0)", "}", ""]
    return "\n".join(out)


def prototypes(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    out = {}
    for m in re.finditer(r"(?m)^([A-Za-z_][\w \t\*]*?)\s*\b(Iron_[a-z0-9_]+)\s*\(([^;{]*?)\)\s*;", text):
        out[m.group(2)] = (m.group(1), m.group(3))
    return out


def c_type(text):
    """A C type without the spellings that do not change how it is passed."""
    text = re.sub(r"\b(struct|const)\b", " ", text)
    return re.sub(r"\s+", "", text)


def signature(ret, params):
    params = params.strip()
    types = []
    if params not in ("", "void"):
        for p in params.split(","):
            p = p.strip()
            m = re.match(r"^(.*[\s\*])([A-Za-z_]\w*)$", p)
            types.append(c_type(m.group(1) if m else p))
    return [c_type(ret)] + types


def same(stub, shim, enums):
    if len(stub) != len(shim):
        return False
    for a, b in zip(stub, shim):
        # An Iron enum is a C enum of 32 bits; the shims take it as an integer.
        if a != b and not (a in enums and b in ("int32_t", "uint32_t")):
            return False
    return True


def main():
    ironc, root = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    with open(os.path.join(root, "src/stdlib/raylib.iron"), encoding="utf-8") as f:
        found = stubs(f.read())
    with open(os.path.join(root, "src/stdlib/iron_raylib.h"), encoding="utf-8") as f:
        shims = prototypes(f.read())

    with tempfile.TemporaryDirectory(prefix="iron-raylib-sig-") as work:
        with open(os.path.join(work, "probe.iron"), "w", encoding="utf-8") as f:
            f.write(probe_program(found))
        run = subprocess.run([ironc, "build", "--borrow-check=off", "--emit-c", "probe.iron"], cwd=work,
                             capture_output=True, text=True,
                             encoding="utf-8", errors="replace")
        generated = os.path.join(work, ".iron-build", "probe.c")
        if run.returncode != 0:
            print(run.stdout[-4000:], run.stderr[-4000:])
            print(f"FAIL: the program that calls every raylib stub does not compile "
                  f"(ironc exit status {run.returncode})")
            return 1
        if not os.path.exists(generated):
            # Say what is there instead: a compiler that succeeds prints nothing.
            print(run.stdout[-4000:], run.stderr[-4000:])
            build_dir = os.path.join(work, ".iron-build")
            wrote = sorted(os.listdir(build_dir)) if os.path.isdir(build_dir) else None
            print(f"FAIL: ironc build --emit-c probe.iron succeeded and wrote no "
                  f".iron-build/probe.c (.iron-build holds: {wrote})")
            return 1
        with open(generated, encoding="utf-8") as f:
            text = f.read()
    emitted = prototypes(text)
    enums = {c_type(e) for e in re.findall(r"typedef enum (Iron_\w+)", text)}

    failures = []
    names = set()
    found = [f for f in found if f[4]]
    for obj, name, _, _, _ in found:
        c_name = f"Iron_{obj.lower()}_{name}"
        names.add(c_name)
        if c_name not in emitted:
            failures.append(f"{obj}.{name}: ironc emitted no prototype for {c_name}")
        elif c_name not in shims:
            failures.append(f"{obj}.{name}: iron_raylib.h does not declare {c_name}")
        else:
            stub, shim = signature(*emitted[c_name]), signature(*shims[c_name])
            if not same(stub, shim, enums):
                failures.append(f"{obj}.{name}: {c_name}\n"
                                f"    stub: {stub[0]} ({', '.join(stub[1:])})\n"
                                f"    shim: {shim[0]} ({', '.join(shim[1:])})")
    for c_name in sorted(set(shims) - names):
        failures.append(f"{c_name}: declared in iron_raylib.h, no stub in raylib.iron")

    for failure in failures:
        print(failure)
    if failures:
        print(f"FAIL: {len(failures)} of {len(found)} raylib stubs and "
              f"{len(shims)} shim prototypes disagree")
        return 1
    print(f"raylib_stub_prototypes OK: {len(found)} stubs, {len(shims)} shim prototypes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
