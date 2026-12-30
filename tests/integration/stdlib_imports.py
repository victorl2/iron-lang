"""A program sees a standard library module only when it imports it by name
(manual 5.9). A module the library itself depends on stays the library's:
`import websocket` does not bring the names of `http`, which websocket.iron
imports. An import is per package: one file's import serves every file.
The vector types `Simd[T, N]` and `Mask[T, N]` need no import, and the
short names `import simd` once gave (`U8x64`) are the program's (#1729)."""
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
# The modules of manual 5.9 that require an import.
MODULES = ("math io time log hint os atomic net http websocket url json crypto "
           "encoding mysql ml raylib").split()
UNDEFINED = re.compile(r"error\[(?:E0200|E0202)\]: (?:undefined identifier|unknown type) '(\w+)'")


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


_ML_BUILDS = None


def commands(module):
    """The commands to try on a program that imports `module`. `build` of a
    program that imports ml looks for the ml backend package before it
    checks the program, and stops there on a machine without one (downloads
    are off here); `check` needs no backend."""
    global _ML_BUILDS
    if module != "ml":
        return ("check", "build")
    if _ML_BUILDS is None:
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "probe.iron").write_text("import ml\nfunc main() {}\n")
            p = subprocess.run([CC, "build", "probe.iron"], cwd=tmp, env=ENV,
                               capture_output=True, text=True)
        _ML_BUILDS = not any(m in p.stderr for m in (
            "needs the ml backend package", "has no backend for Windows yet"))
        if not _ML_BUILDS:
            print("no ml backend installed: programs that import ml are checked, not built")
    return ("check", "build") if _ML_BUILDS else ("check",)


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
        for cmd in commands(importer):
            found = undefined_lines(cmd, path, text)
            for module, name, line in expect:
                if found.get(line) != name:
                    raise SystemExit(
                        f"{cmd}: with {head.strip() or 'no import'}, '{name}' of module "
                        f"{module} is visible")
        total += len(expect)
        # The module's own names are there once it is imported.
        if importer:
            lines, expect = probes(names, set(MODULES) - {importer})
            found = undefined_lines("check", path, head + "\n".join(lines) +
                                    "\nfunc main() { val x: Int = \"\" }\n")
            if found:
                raise SystemExit(f"import {importer} does not define {sorted(found.values())[:5]}")
    print(f"{total} uses of names from modules that were not imported", flush=True)

    # The program's names stay the program's (#1480), and the vector types
    # need no import, beside a module that uses them itself (json).
    for text, out in (
        ("import json\nobject U8x64 { val n: Int }\nfunc main() {\n"
         "    val r = Json.parse(\"[1, 2.5]\")\n    println(\"{U8x64(3).n} {r.value_or(Json.null())}\")\n}\n",
         "3 [1,2.5]\n"),
        ("import json\nfunc main() {\n    val v: Simd[UInt8, 16] = Simd[UInt8, 16].splat(UInt8(7))\n"
         "    val r = Json.parse(\"[1, 2.5]\")\n    println(\"{v[3]} {r.value_or(Json.null())}\")\n}\n",
         "7 [1,2.5]\n"),
    ):
        path.write_text(text)
        p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != out:
            raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    # There is no standard module named simd (#1729).
    for imports in ("import simd\n", "import simd\nimport json\n"):
        path.write_text(imports + "func main() {}\n")
        for cmd in ("check", "build"):
            p = subprocess.run([CC, cmd, path.name], cwd=work, env=ENV, capture_output=True, text=True)
            if p.returncode != 1 or "error[E0209]: module 'simd' not found" not in p.stderr:
                raise SystemExit(f"{cmd} exited {p.returncode}\n{p.stderr[:3000]}")
    # A short name is the program's to declare, as a type or as a value.
    for imports in ("", "import json\n"):
        path.write_text(imports + "func f(v: U8x16) {}\n"
                        "func main() { val m = M8x64.from_bits(UInt64(1)) }\n")
        p = subprocess.run([CC, "check", path.name], cwd=work, env=ENV, capture_output=True, text=True)
        if (p.returncode != 1 or "unknown type 'U8x16'" not in p.stderr
                or "undefined identifier 'M8x64'" not in p.stderr or "/stdlib/" in p.stderr):
            raise SystemExit(f"check exited {p.returncode}\n{p.stderr[:3000]}")
        path.write_text(imports + "object U8x64 { val n: Int }\n"
                        "func main() { println(\"{U8x64(3).n}\") }\n")
        p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != "3\n":
            raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    # websocket.iron patches HttpConnection for itself. The program patches
    # and names what it imported: http under `import websocket` is neither a
    # patch target nor a suggestion, and both imports give both modules.
    path.write_text("import websocket\npatch object HttpConnection {\n"
                    "    func port() -> Int { return 0 }\n}\n"
                    "func main() { val r = HttpReqest(1) }\n")
    p = subprocess.run([CC, "check", path.name], cwd=work, env=ENV, capture_output=True, text=True)
    if (p.returncode != 1 or "error[E0254]: patch target 'HttpConnection' not found" not in p.stderr
            or "undefined identifier 'HttpReqest'" not in p.stderr or "HttpRequest" in p.stderr
            or "/stdlib/" in p.stderr):
        raise SystemExit(f"check exited {p.returncode}\n{p.stderr[:3000]}")
    path.write_text("import websocket\nfunc main() {\n"
                    "    val r = WebSocket.connect(\"ws://127.0.0.1:1\", \"\", 1024, 200)\n"
                    "    println(\"{r.is_err()} {WebSocket.is_open(WebSocket(0))}\")\n}\n")
    p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
    if p.returncode != 0 or p.stdout != "true false\n":
        raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    path.write_text("import websocket\nimport http\n"
                    "func upgrade(c: HttpConnection, r: HttpRequest) -> Bool {\n"
                    "    return HttpConnection.upgrade_websocket(c, r, 1024, 200).is_ok()\n}\n"
                    "func main() { println(\"{Http.get(\"http://127.0.0.1:1/\", 200).is_err()}\") }\n")
    p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
    if p.returncode != 0 or p.stdout != "true\n":
        raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")

    # An import is per package (manual 5.9): a module imported by one file
    # is there in every file, in types and in expressions, and a module no
    # file imports is in none, whatever the library's own imports.
    shared = work / "shared"
    (shared / "src").mkdir(parents=True)
    (shared / "iron.toml").write_text('[package]\nname = "shared"\nversion = "0.1.0"\n')
    (shared / "src/imports.iron").write_text("import math\nimport websocket\n")
    (shared / "src/main.iron").write_text(
        "func main() {\n    val m: WebSocketMessage? = null\n"
        "    println(\"{Math.floor(root(16.0))} {m == null} {served()}\")\n}\n")
    (shared / "src/root.iron").write_text(
        "pub func root(x: Float) -> Float { return Math.sqrt(x) }\n")
    served = "pub func served() -> Bool {\n    val r: HttpRequest? = null\n" \
             "    return Http.get(\"http://127.0.0.1:1/\", 200).is_err() and r == null\n}\n"
    (shared / "src/served.iron").write_text("pub func served() -> Bool { return true }\n")
    p = subprocess.run([IRON, "run"], cwd=shared, env=ENV, capture_output=True, text=True)
    if p.returncode != 0 or p.stdout != "4 true true\n":
        raise SystemExit(f"package run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    (shared / "src/served.iron").write_text(served)
    p = subprocess.run([IRON, "check"], cwd=shared, env=ENV, capture_output=True, text=True)
    if (p.returncode != 1 or "unknown type 'HttpRequest'" not in p.stderr
            or "undefined identifier 'Http'" not in p.stderr or "/stdlib/" in p.stderr):
        raise SystemExit(f"package check exited {p.returncode}\n{p.stderr[:3000]}")
    (shared / "src/root.iron").write_text(
        "import http\npub func root(x: Float) -> Float { return Math.sqrt(x) }\n")
    p = subprocess.run([IRON, "run"], cwd=shared, env=ENV, capture_output=True, text=True)
    if p.returncode != 0 or p.stdout != "4 true true\n":
        raise SystemExit(f"package run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")
    (shared / "src/imports.iron").write_text("import websocket\n")
    p = subprocess.run([IRON, "check"], cwd=shared, env=ENV, capture_output=True, text=True)
    if p.returncode != 1 or "undefined identifier 'Math'" not in p.stderr:
        raise SystemExit(f"package check exited {p.returncode}\n{p.stderr[:3000]}")

    # The vector types are there in every file of a package with no
    # import, in types and in expressions, whatever the package imports.
    package = work / "package"
    (package / "src").mkdir(parents=True)
    (package / "iron.toml").write_text('[package]\nname = "demo"\nversion = "0.1.0"\n')
    (package / "src/main.iron").write_text(
        "func main() {\n    val v: Simd[UInt8, 16] = Simd[UInt8, 16].splat(UInt8(2))\n"
        "    println(\"{lane()} {v[0]}\")\n}\n")
    for imports in ("", "import json\n"):
        (package / "src/lane.iron").write_text(
            imports + "pub func lane() -> Int {\n"
            "    val v: Simd[UInt8, 16] = Simd[UInt8, 16].splat(UInt8(7))\n"
            "    return Int(v[1])\n}\n")
        p = subprocess.run([IRON, "run"], cwd=package, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != "7 2\n":
            raise SystemExit(f"package run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")

    # A private declaration in another file used to hide the built-in
    # receiver but leave the type annotation alone. Reject the declaration.
    (package / "src/main.iron").write_text(
        "func main() {\n"
        "    val v: Simd[UInt8, 16] = Simd[UInt8, 16].splat(3)\n"
        "    val m: Mask[UInt8, 16] = Mask[UInt8, 16].from_bits(1)\n"
        "}\n")
    (package / "src/lane.iron").write_text("val Mask = [1, 2, 3]\nobject Simd { val n: Int }\n")
    p = subprocess.run([IRON, "check"], cwd=package, env=ENV, capture_output=True, text=True)
    if (p.returncode != 1 or p.stderr.count("error[E0201]") != 2 or "E0320" in p.stderr
            or any(f"'{name}' is a built-in type name" not in p.stderr for name in ("Simd", "Mask"))):
        raise SystemExit(f"conflicting type names: check exited {p.returncode}\n{p.stderr[:3000]}")


with tempfile.TemporaryDirectory() as temp:
    test(Path(temp))
print("stdlib_imports OK")
