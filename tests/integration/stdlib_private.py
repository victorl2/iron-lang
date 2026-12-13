"""What the standard library keeps to itself (manual 5.10, #1524, #1525).

The library's top-level helper functions, tables and `extern` declarations,
and the fields that hold a runtime handle, are private to the library: a
program that names one gets E0320. Everything else in the library is as
reachable as before. The list is src/analyzer/stdlib_private.c; this test
checks it against the library sources and then against the compiler, one
generated use per name."""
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
# Modules that need an import (manual 5.9); the other files are always there.
MODULES = ("math io time log hint os atomic net http websocket url json crypto "
           "encoding mysql ml raylib").split()

# Top-level functions and globals that stay reachable. The documented ones:
# every global of raylib (colors and constants, docs/raylib.md) and the two
# earlier list forms of docs/json.md. And two helpers of the json scanner
# that tests/json/conformance/semantics.iron calls: whether a test may reach
# an internal is the owner's call, so they are not hidden here.
OPEN_DECLS = {"json_encode_list", "json_decode_list",
              "json_matching_prefix", "json_validate_repeated_spans"}
# Fields that hold a runtime handle and stay reachable because a test or an
# app of the repository uses them. Descriptors (`fd`) are left as a family:
# apps/inventory writes to a connection with TcpSocket(connection.fd).
# tests/fuzz/pf_ws.py passes made-up WebSocket handles to the runtime.
OPEN_FIELDS = {("Hasher", "handle"), ("MysqlStmt", "handle"), ("MysqlResult", "handle"),
               ("WebSocket", "handle")}
# The representation of a task: a program cannot name these types at all
# (E0202, "task handles can only be created by spawn").
TASK_TYPES = {"IronTaskTicket", "IronTaskHandle"}
# Objects the compiler constructs itself from `Name(args)` (manual 9.9 and
# 9.10): there is no field-wise constructor to reject.
BUILT_BY_COMPILER = {"Arena", "Box", "Channel", "Map", "Set", "Mutex", "RWLock"}
# The names a field that holds a runtime handle has in the library. A new
# field of one of these names is private or is stated in OPEN_FIELDS.
HANDLE_NAMES = {"inner", "handle", "raw", "opaque", "reserved", "context", "tls"}
PRIVATE = re.compile(r"error\[E0320\]: (?:'(\w+)'|field '(\w+)' of '(\w+)'( \(set by its "
                     r"field-wise constructor\))?) is private to the standard library"
                     r"(?:: a reflection loop of this function uses it)?$")


def table():
    text = (ROOT / "src/analyzer/stdlib_private.c").read_text()
    decls = re.search(r"BEGIN PRIVATE DECLS \*/(.*?)/\* END PRIVATE DECLS", text, re.S).group(1)
    fields = re.search(r"BEGIN PRIVATE FIELDS \*/(.*?)/\* END PRIVATE FIELDS", text, re.S).group(1)
    return (re.findall(r'^\s*"(\w+)",$', decls, re.M),
            re.findall(r'^\s*\{ "(\w+)", "(\w+)" \},$', fields, re.M))


def strip(text):
    return re.sub(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|--[^\n]*', ' ', text)


def inventory():
    """Per library file: top-level functions and globals (name, is extern),
    and objects (name, generic arity, has an init, fields as (name, type))."""
    decls, objects = {}, {}
    for path in sorted(LIB.glob("*.iron")):
        code = strip(path.read_text())
        decls[path.stem], objects[path.stem] = [], []
        for m in re.finditer(r'^(extern\s+)?(func|val|var)\s+(\w+)(\[[^\]]*\])?(\.)?', code, re.M):
            extern, kind, name, generics, method = m.groups()
            if method or (kind == "func" and generics and code[m.end():m.end() + 1] == "."):
                continue  # func [T].method
            decls[path.stem].append((name, bool(extern)))
        for m in re.finditer(r'^(?:(?:threadsafe|nocopy)\s+)*object\s+(\w+)(\[[^\]]*\])?[^{\n]*\{',
                             code, re.M):
            depth, pos, body = 1, m.end(), []
            while depth:
                c = code[pos]
                depth += (c == "{") - (c == "}")
                if depth == 1 or (depth == 0 and c != "}"):
                    body.append(c)
                elif c == "{" and depth == 2:
                    body.append("\n")  # a member body: keep its header line apart
                pos += 1
            body = "".join(body)
            fields = re.findall(r'(?:^|[\n{;])\s*(?:val|var)\s+(\w+)\s*:\s*([^\n}]+?)\s*(?=$|\n|})',
                                body)
            arity = m.group(2).count(",") + 1 if m.group(2) else 0
            objects[path.stem].append((m.group(1), arity, bool(re.search(r'^\s*init\b', body, re.M)),
                                       fields))
    return decls, objects


def module_of(stem):
    module = "ml" if stem.startswith("ml") else stem
    return module if module in MODULES else None


def check_list(private_decls, private_fields, decls, objects):
    """The list names what the sources declare, and nothing that holds a
    handle was left out without being stated above."""
    all_decls = {n: (stem, extern) for stem, ds in decls.items() for n, extern in ds}
    all_objects = {o[0]: o for os_ in objects.values() for o in os_}
    if len(set(private_decls)) != len(private_decls) or len(set(private_fields)) != len(private_fields):
        raise SystemExit("a name is listed twice in stdlib_private.c")
    for name in private_decls:
        if name not in all_decls:
            raise SystemExit(f"stdlib_private.c lists '{name}', which the library does not declare")
    for obj, field in private_fields:
        if obj not in all_objects or field not in [f for f, _ in all_objects[obj][3]]:
            raise SystemExit(f"stdlib_private.c lists '{obj}.{field}', which the library does not declare")
    for name, (stem, extern) in sorted(all_decls.items()):
        if name in private_decls:
            if name in OPEN_DECLS:
                raise SystemExit(f"'{name}' is both private and stated reachable")
            continue
        if extern:
            raise SystemExit(f"extern '{name}' of {stem}.iron is not private to the library")
        if stem != "raylib" and name not in OPEN_DECLS:
            raise SystemExit(f"top-level '{name}' of {stem}.iron is neither private to the "
                             f"library nor stated reachable in this test")
    private = set(private_fields)
    sealed = {o for o, (_, _, _, fields) in all_objects.items()
              if fields and all((o, f) in private for f, _ in fields)}
    for obj, (_, _, _, fields) in sorted(all_objects.items()):
        for field, typ in fields:
            holds = (field in HANDLE_NAMES and (typ in ("Int", "UInt") or typ.startswith("*"))) \
                or (field.startswith("_") and typ == "Int") \
                or (typ.startswith("shared ") and typ[7:].rstrip("?") in sealed)
            if holds and (obj, field) not in private and (obj, field) not in OPEN_FIELDS \
                    and obj not in TASK_TYPES \
                    and obj != "JsonTreeReader":  # a parser's working state, not a handle object
                raise SystemExit(f"'{obj}.{field}: {typ}' holds a runtime handle and is neither "
                                 f"private to the library nor stated reachable in this test")
    # Internal means documented nowhere.
    docs = "\n".join(p.read_text(errors="replace") for p in sorted((ROOT / "docs").rglob("*.md")))
    for name in private_decls:
        if re.search(rf"\b{name}\b", docs):
            raise SystemExit(f"'{name}' is private to the library and named under docs/")


def run(cmd, path, text):
    path.write_text(text)
    p = subprocess.run([CC, cmd, path.name], cwd=path.parent, env=ENV,
                       capture_output=True, text=True)
    if p.returncode not in (0, 1):
        raise SystemExit(f"{cmd} {path.name} exited {p.returncode}\n{p.stderr[:3000]}")
    found, pending = {}, None
    for line in p.stderr.split("\n"):
        m = PRIVATE.match(line)
        if m:
            pending = m.group(1) or (m.group(3), m.group(2), bool(m.group(4)))
            continue
        if re.match(r"(?:error|warning)\[", line):
            pending = None
            continue
        m = re.match(rf"\s*--> {re.escape(path.name)}:(\d+):\d+", line)
        if m and pending:
            found.setdefault(int(m.group(1)), set()).add(pending)
            pending = None
    if "/stdlib/" in "".join(l for l in p.stderr.split("\n") if l.lstrip().startswith("-->")):
        raise SystemExit(f"{cmd}: an error is reported inside the library\n{p.stderr[:3000]}")
    return found, p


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
    private_decls, private_fields = table()
    decls, objects = inventory()
    if not private_decls or not private_fields:
        raise SystemExit("stdlib_private.c could not be read")
    if not any(o[0] == "JsonBuildContext" and o[3] == [("reserved", "Int")] for o in objects["json"]) \
            or ("iron_worker_pool_close", True) not in decls["concurrency"] \
            or not any(o[0] == "Pool" and o[2] for o in objects["concurrency"]):
        raise SystemExit("incomplete stdlib inventory")
    check_list(private_decls, private_fields, decls, objects)
    private = set(private_fields)
    path = work / "client.iron"
    rejected = reachable = 0
    seen_decls, seen_fields, seen_ctors = set(), set(), set()
    for stem in sorted(objects):
        module = module_of(stem)
        head = f"import {module}\n" if module else "\n"
        # One function per use, so one error cannot hide another.
        lines, expect = [], []
        for name, _ in decls[stem]:
            lines.append(f"func probe_{len(lines)}() {{ val probe_v = {name} }}")
            expect.append((len(lines) + 1, name if name in private_decls else None, name))
        for obj, arity, has_init, fields in objects[stem]:
            if obj in TASK_TYPES:
                continue
            args = "[" + ", ".join(["Int"] * arity) + "]" if arity else ""
            for field, _ in fields:
                lines.append(f"func probe_{len(lines)}(x: {obj}{args}) {{ val probe_v = x.{field} }}")
                expect.append((len(lines) + 1, (obj, field, False) if (obj, field) in private else None,
                               f"{obj}.{field}"))
            hidden = [f for f, _ in fields if (obj, f) in private]
            if hidden and not has_init and obj not in BUILT_BY_COMPILER:
                lines.append(f"func probe_{len(lines)}() {{ val probe_v = {obj}() }}")
                expect.append((len(lines) + 1, (obj, hidden[0], True), f"{obj}()"))
        if not lines:
            continue
        text = head + "\n".join(lines) + "\nfunc main() {}\n"
        for cmd in commands(module):
            found, _ = run(cmd, path, text)
            for line, want, what in expect:
                got = found.get(line, set())
                if want is None and got:
                    raise SystemExit(f"{cmd}: '{what}' of {stem}.iron is no longer reachable: {got}")
                if want is not None and got != {want}:
                    raise SystemExit(f"{cmd}: '{what}' of {stem}.iron is not rejected as private "
                                     f"to the library (got {got or 'no E0320'})")
        for _, want, _ in expect:
            if want is None:
                reachable += 1
            else:
                rejected += 1
                if isinstance(want, str):
                    seen_decls.add(want)
                elif want[2]:
                    seen_ctors.add(want[0])
                else:
                    seen_fields.add(want[:2])
    if seen_decls != set(private_decls) or seen_fields != private:
        raise SystemExit("a listed name was not exercised: "
                         f"{sorted(set(private_decls) - seen_decls)} {sorted(private - seen_fields)[:5]}")
    print(f"{rejected} uses rejected ({len(seen_decls)} top-level names, {len(seen_fields)} fields, "
          f"{len(seen_ctors)} field-wise constructors), {reachable} uses still reachable", flush=True)

    # The programs of #1524 and #1525.
    for text, errors in (
        ("import json\nfunc main() {\n    val b = JsonBuffer(4096)\n    val w = JsonWriter(shared b)\n"
         "    w.begin_object()\n    println(w.finish())\n}\n",
         {3: {("JsonBuffer", "handle", True)}, 4: {("JsonWriter", "buf", True)}}),
        ("func main() {\n    val p = Pool(\"x\", 2)\n    iron_worker_pool_close(p.handle)\n}\n",
         {3: {"iron_worker_pool_close", ("Pool", "handle", False)}}),
        ("func main() {\n    val a = Arena(12345)\n    println(\"{a.inner} {a.used()}\")\n}\n",
         {3: {("Arena", "inner", False)}}),
        ("import json\nfunc main() {\n    println(\"{json_validate_blocks(\"[1]\", 8)} {JSON_POW10[3]}\")\n}\n",
         {3: {"json_validate_blocks", "JSON_POW10"}}),
        # Through a pointer, a shared handle, an optional and a list element.
        ("import atomic\nfunc f(p: *AtomicInt, s: shared AtomicInt, o: AtomicInt?, xs: [AtomicInt]) {\n"
         "    val a = p.cell\n    val b = s.cell\n    if o != null { val c = o.cell }\n"
         "    val d = xs[0].cell\n}\nfunc main() {}\n",
         {3: {("AtomicInt", "cell", False)}, 4: {("AtomicInt", "cell", False)},
          5: {("AtomicInt", "cell", False)}, 6: {("AtomicInt", "cell", False)}}),
        # A program's patch of a library type, its own methods, lambdas
        # and global initializers are the program's code.
        ("val OPENED = iron_worker_pool_open(\"g\", 1)\npatch object Pool {\n"
         "    readonly func raw_handle() -> Int {\n        iron_worker_pool_close(self.handle)\n"
         "        return 1\n    }\n}\nobject Mine {\n    val p: Int\n"
         "    func peek(a: Arena) -> Int { return a.inner }\n}\n"
         "func main() {\n    val f = func() -> Int { val a = Arena(8)\n        return a.inner }\n}\n",
         {1: {"iron_worker_pool_open"}, 4: {"iron_worker_pool_close", ("Pool", "handle", False)},
          10: {("Arena", "inner", False)}, 14: {("Arena", "inner", False)}}),
        # A write is a use like a read.
        ("func main() {\n    var sb = StringBuilder.new()\n    sb.data = 12345\n    sb.data += 1\n}\n",
         {3: {("StringBuilder", "data", False)}, 4: {("StringBuilder", "data", False)}}),
        # A reflection loop gives its body the span of the reflected field,
        # which is in the library when the type is: the code is still the
        # program's. Reported on the function that holds the loop.
        ("import json\nfunc dump[T](x: T) {\n    comptime for f in fields(T) {\n"
         "        println(\"{f.name} {x.(f)}\")\n    }\n}\n"
         "func forge(x: Arena) {\n    comptime for f in fields(Arena) {\n"
         "        val b = JsonBuffer(4096)\n        println(\"{JSON_POW10[3]} {x.inner}\")\n    }\n}\n"
         "func main() {\n    val p = Pool(\"x\", 1)\n    dump(p)\n    dump(Arena(64))\n}\n",
         {2: {("Pool", "handle", False), ("Arena", "inner", False)},
          7: {("JsonBuffer", "handle", True), ("Arena", "inner", False), "JSON_POW10"}}),
        # Allocation forms of a field-wise constructor.
        ("import json\nfunc main() {\n    val a = shared JsonBuffer(1)\n    val b = heap JsonBuffer(1)\n"
         "    free b\n}\n",
         {3: {("JsonBuffer", "handle", True)}, 4: {("JsonBuffer", "handle", True)}}),
    ):
        for cmd in ("check", "build"):
            found, p = run(cmd, path, text)
            if found != errors or p.returncode != 1:
                raise SystemExit(f"{cmd} exited {p.returncode}: {found}\n{text}\n{p.stderr[:3000]}")

    # A source path that cannot be quoted in a file marker (it holds a
    # `"`): the library is then told apart by line, and stays private.
    # Windows allows no `"` in a file name, so no such path exists there.
    if os.name != "nt":
        odd = work / 'cli"ent.iron'
        odd.write_text("import json\nfunc dump[T](x: T) {\n    comptime for f in fields(T) {\n"
                       "        println(\"{x.(f)}\")\n    }\n}\n"
                       "func main() {\n    val p = Pool(\"x\", 2)\n    iron_worker_pool_close(p.handle)\n"
                       "    val b = JsonBuffer(4096)\n    dump(p)\n    println(\"{Json.parse(\"[1]\").value}\")\n}\n")
        for cmd in ("check", "build"):
            p = subprocess.run([CC, cmd, odd.name], cwd=work, env=ENV, capture_output=True, text=True)
            if p.returncode != 1 or p.stderr.count("error[E0320]") != 4 or p.stderr.count("error[") != 4 \
                    or p.stderr.count("is private to the standard library") != 4:
                raise SystemExit(f"{cmd} of an unquotable path exited {p.returncode}\n{p.stderr[:3000]}")

    # The library goes on using what it keeps to itself, and a program's
    # own fields and functions of the same names are the program's.
    for text, out in (
        ("import json\nimport atomic\nobject Mine { val handle: Int\n val inner: Int }\n"
         "func json_validate_block(x: Int) -> Int { return x + 1 }\n"
         "func main() {\n    val p = Pool(\"x\", 2)\n    val a = Arena(4096)\n    val n = AtomicInt.new(5)\n"
         "    var sb = StringBuilder.with_capacity(8)\n    sb.push_str(\"sb\")\n"
         "    val m = Mine(3, 4)\n    val r = Json.parse(\"[1, 2.5e3]\")\n"
         "    val b = Box(7)\n    val mu = Mutex(8)\n    val g = mu.lock()\n"
         "    println(\"{a.used()} {n.get()} {sb.finish()} {m.handle + m.inner} {r.value} {r.error} \"\n"
         "            + \"{Json.validate(\"[1]\")} {b.unwrap()} {g.get()} {json_validate_block(1)}\")\n}\n",
         "0 5 sb 7 [1,2500.0] 0 true 7 8 2\n"),
    ):
        path.write_text(text)
        p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
        if p.returncode != 0 or p.stdout != out:
            raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")

    # Reflection over a program's own object that holds a library value
    # reads the program's field, and the properties of a library field
    # (not its value) stay readable.
    path.write_text(
        "import atomic\nobject Rec {\n    val id: Int\n    val hits: AtomicInt\n}\n"
        "func names[T](x: T) -> String {\n    var out = \"\"\n    comptime for f in fields(T) {\n"
        "        out = out + f.name + \" \"\n    }\n    return out\n}\n"
        "func total[T](x: T) -> Int {\n    var n = 0\n    comptime for f in fields(T) {\n"
        "        comptime match f.type {\n            Int -> { n += x.(f) }\n"
        "            AtomicInt -> { n += x.(f).get() }\n            else -> {}\n        }\n    }\n"
        "    return n\n}\n"
        "func main() {\n    val r = Rec(1, AtomicInt.new(41))\n"
        "    println(\"{names(r)}{names(r.hits)}{total(r)}\")\n}\n")
    p = subprocess.run([CC, "run", path.name], cwd=work, env=ENV, capture_output=True, text=True)
    if p.returncode != 0 or p.stdout != "id hits cell 42\n":
        raise SystemExit(f"run exited {p.returncode}: {p.stdout!r}\n{p.stderr[:3000]}")

    # Every file of a package is outside the library.
    package = work / "package"
    (package / "src").mkdir(parents=True)
    (package / "iron.toml").write_text('[package]\nname = "demo"\nversion = "0.1.0"\n')
    (package / "src/main.iron").write_text("func main() { println(\"{peek()}\") }\n")
    (package / "src/peek.iron").write_text(
        "pub func peek() -> Int {\n    val p = Pool(\"x\", 1)\n    iron_worker_pool_close(p.handle)\n"
        "    return 0\n}\n")
    p = subprocess.run([IRON, "check"], cwd=package, env=ENV, capture_output=True, text=True)
    if p.returncode != 1 or p.stderr.count("is private to the standard library") != 2:
        raise SystemExit(f"package check exited {p.returncode}\n{p.stderr[:3000]}")


with tempfile.TemporaryDirectory() as temp:
    test(Path(temp))
print("stdlib_private OK")
