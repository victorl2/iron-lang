"""A program sees a standard library module only when it imports it by name
(manual 5.9). A module the library itself depends on stays the library's:
`import json` does not bring the names of `simd`, which json.iron imports."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

CC = Path(sys.argv[1]).resolve()
IRON = Path(sys.argv[2]).resolve()
ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "src/stdlib"
ENV = dict(os.environ, IRON_OFFLINE="1")
# The modules of manual 5.9 that require an import, and `simd` (manual 3.x).
MODULES = ("math io time log hint os atomic net http websocket url json crypto "
           "encoding mysql ml raylib simd").split()
# `import websocket` also gives the whole of `http`: the server side of a
# WebSocket is HttpConnection.upgrade_websocket, and the examples rely on
# it. Whether that stays is the owner's call; until then it is stated here
# so that no other pair joins it unnoticed.
IMPLIED = {("websocket", "http")}
UNDEFINED = re.compile(r"error\[(?:E0200|E0202)\]: (?:undefined identifier|unknown type) '(\w+)'")


def simd_aliases():
    prefixes = "U8 I8 M8 U16 I16 M16 U32 I32 F32 M32 U64 I64 F64 M64".split()
    return [f"{p}x{n}" for p in prefixes for n in (1, 2, 4, 8, 16, 32, 64, 128)]


def inventory():
    """Top-level names per module: (name, is a type, generic arity)."""
    names = {m: [] for m in MODULES}
    for path in sorted(LIB.glob("*.iron")):
        module = "ml" if path.stem.startswith("ml") else path.stem
        if module not in names:
            continue
        code = re.sub(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|--[^\n]*', ' ', path.read_text())
        for m in re.finditer(r'^(?:(?:threadsafe|nocopy|extern)\s+)*'
                             r'(object|enum|interface|func|val|var)\s+(\w+)(\[[^\]]*\])?(\.)?',
                             code, re.M):
            kind, name, generics, method = m.groups()
            if method or (kind == "func" and generics and re.match(r'\[\w+\]$', generics)
                          and code[m.end():m.end() + 1] == "."):
                continue  # func Type.method and func [T].method
            arity = generics.count(",") + 1 if generics and kind != "func" else 0
            names[module].append((name, kind in ("object", "enum", "interface"), arity,
                                  kind == "interface"))
    names["simd"] = [(n, True, 0, True) for n in simd_aliases()]
    return names


def probes(names, skip):
    """One function per use, so one failed lookup cannot hide another."""
    lines, expect = [], []
    for module in MODULES:
        if module in skip:
            continue
        for name, is_type, arity, type_only in names[module]:
            if is_type:
                args = "[" + ", ".join(["Int"] * arity) + "]" if arity else ""
                lines.append(f"func probe_{len(lines)}(x: {name}{args}?) {{}}")
                expect.append((module, name, len(lines)))
            if not type_only:
                lines.append(f"func probe_{len(lines)}() {{ val probe_v = {name} }}")
                expect.append((module, name, len(lines)))
    return lines, expect


def undefined_lines(cmd, path, text):
    path.write_text(text)
    p = subprocess.run([CC, cmd, path.name], cwd=path.parent, env=ENV,
                       capture_output=True, text=True)
    if p.returncode != 1:
        raise SystemExit(f"{cmd} {path.name} exited {p.returncode}\n{p.stderr[:3000]}")
    found, pending = {}, None
    for line in p.stderr.split("\n"):
        m = UNDEFINED.match(line)
        if m:
            pending = m.group(1)
            continue
        if re.match(r"(?:error|warning)\[", line):
            pending = None
            continue
        m = re.match(rf"\s*--> {re.escape(path.name)}:(\d+):\d+", line)
        if m and pending:
            found[int(m.group(1)) - 1] = pending
            pending = None
    return found


def test(work):
    names = inventory()
    for module in MODULES:
        if not names[module]:
            raise SystemExit(f"no top-level names found for module {module}")
    if not any(n[0] == "json_validate_blocks" for n in names["json"]):
        raise SystemExit("incomplete stdlib name inventory")
    path = work / "client.iron"
    total = 0
    for importer in [None] + MODULES:
        # raylib declares names that json and ml declare too.
        head = f"import {importer}\n" if importer else "\n"
        lines, expect = probes(names, {importer})
        text = head + "\n".join(lines) + "\nfunc main() {}\n"
        for cmd in ("check", "build"):
            found = undefined_lines(cmd, path, text)
            for module, name, line in expect:
                seen = found.get(line) == name
                implied = (importer, module) in IMPLIED
                if seen == implied:
                    raise SystemExit(
                        f"{cmd}: with {head.strip() or 'no import'}, '{name}' of module "
                        f"{module} is {'not visible' if seen else 'visible'}")
        total += len(expect)
        # The module's own names are there once it is imported.
        if importer:
            lines, expect = probes(names, set(MODULES) - {importer})
            found = undefined_lines("check", path, head + "\n".join(lines) +
                                    "\nfunc main() { val x: Int = \"\" }\n")
            if importer == "simd":
                # Not every width exists (F32x1, U8x128): those stay unknown.
                found = {k: v for k, v in found.items() if v in ("U8x16", "U8x64", "M8x64", "U64x8")}
            if found:
                raise SystemExit(f"import {importer} does not define {sorted(found.values())[:5]}")
    print(f"{total} uses of names from modules that were not imported", flush=True)

    # The library keeps using its own import, and the program's names stay
    # the program's (#1480).
    for text, out in (
        ("import json\nobject U8x64 { val n: Int }\nfunc main() {\n"
         "    val r = Json.parse(\"[1, 2.5]\")\n    println(\"{U8x64(3).n} {r.value}\")\n}\n",
         "3 [1,2.5]\n"),
        ("import simd\nimport json\nfunc main() {\n    val v: U8x16 = U8x16.splat(UInt8(7))\n"
         "    val r = Json.parse(\"[1, 2.5]\")\n    println(\"{v[3]} {r.value}\")\n}\n",
         "7 [1,2.5]\n"),
    ):
        path.write_text(text)
        p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != out:
            raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    # With its own import the program's duplicate is still one.
    path.write_text("import simd\nobject U8x64 { val n: Int }\nfunc main() {}\n")
    p = subprocess.run([CC, "check", path.name], cwd=work, env=ENV, capture_output=True, text=True)
    if p.returncode != 1 or "error[E0201]" not in p.stderr or "/stdlib/" in p.stderr:
        raise SystemExit(p.stderr[:3000])
    # In a package a module imported by one file is there in every file;
    # so are the short names, in types and in expressions, with or without
    # the library's own import of simd.
    package = work / "package"
    (package / "src").mkdir(parents=True)
    (package / "iron.toml").write_text('[package]\nname = "demo"\nversion = "0.1.0"\n')
    (package / "src/main.iron").write_text(
        "func main() {\n    val v: U8x16 = U8x16.splat(UInt8(2))\n    println(\"{lane()} {v[0]}\")\n}\n")
    for imports in ("import simd\n", "import simd\nimport json\n"):
        (package / "src/lane.iron").write_text(
            imports + "pub func lane() -> Int {\n    val v: U8x16 = U8x16.splat(UInt8(7))\n"
            "    return Int(v[1])\n}\n")
        p = subprocess.run([IRON, "run"], cwd=package, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != "7 2\n":
            raise SystemExit(f"package run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    (package / "src/lane.iron").write_text("import json\npub func lane() -> Int { return 7 }\n")
    p = subprocess.run([IRON, "check"], cwd=package, env=ENV, capture_output=True, text=True)
    if p.returncode != 1 or "unknown type 'U8x16'" not in p.stderr:
        raise SystemExit(f"package check exited {p.returncode}\n{p.stderr[:3000]}")


with tempfile.TemporaryDirectory() as temp:
    test(Path(temp))
print("stdlib_imports OK")
