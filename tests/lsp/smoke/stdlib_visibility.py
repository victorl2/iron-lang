#!/usr/bin/env python3
"""Completion, hover and definition agree with the checker on what of the
standard library a program can name (#1559).

    stdlib_visibility.py <ironls> [PART PARTS]

Three requests for each name and field of the library take long (#3777), so
the suite asks for them in PARTS runs; the first one asks all the rest.

Drives ironls over stdio (plain Python, the Client of package_files.py).

Private to the library (#1546, E0320; the list is
src/analyzer/stdlib_private.c). Per library file that has a listed name, one
document with the module's import and one function per use, generated from
the list and the library sources as tests/integration/stdlib_private.py
does:
  - a private field is not offered after `x.`, has no hover and no
    definition; every other field of the same object is offered, has a
    hover and a definition in that library file
  - a listed top-level name is not offered with the whole name typed, has
    no hover and no definition

Hidden by a missing import (#1547, E0202 / E0254): http is loaded under
`import websocket` alone, and the program cannot name it. For every object,
enum and interface of http.iron, as a parameter type:
  - under `import websocket`: no hover, no definition, not offered in a
    type position
  - under `import websocket` and `import http`: all three answer
  - the program's own `patch object HttpConnection` under `import websocket`
    alone (E0254) is not offered; with `import http` it is
  - an import in another file of the package counts (manual 5.9)

Controls: a program's own object with fields named like private ones and a
program's own function named like a private one answer; methods of a type
with a private field answer; asking again after other documents were
analyzed gives the same answers; a library file opened as the document
answers as before.
"""
import os
from pathlib import Path
import re
import sys
import tempfile
import time
from urllib.parse import urlparse
from urllib.request import url2pathname

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "integration"))
from package_files import Client  # noqa: E402
from stdlib_inventory import LIB, TASK_TYPES, inventory, module_of, strip, table  # noqa: E402


def labels(result):
    items = result.get("items", []) if isinstance(result, dict) else (result or [])
    return {i["label"] for i in items}


def hover_text(h):
    if not h:
        return None
    c = h.get("contents")
    return c.get("value") if isinstance(c, dict) else str(c)


def locations(d):
    if not d:
        return []
    return d if isinstance(d, list) else [d]


def target_uri(loc):
    return loc.get("targetUri") or loc.get("uri")


class Session:
    """One server over one root; each document in a directory of its own
    (the files of one directory with an iron.toml are one package)."""

    def __init__(self, ironls, root):
        self.root = root
        self.c = Client(ironls, root)
        root_uri = Path(root).as_uri()
        self.c.request("initialize", {
            "processId": os.getpid(), "rootUri": root_uri, "capabilities": {},
            "workspaceFolders": [{"uri": root_uri, "name": "vis"}]})
        self.c.notify("initialized", {})
        self.n = 0

    def write(self, text, rel=None, files=None):
        if rel is None:
            self.n += 1
            rel = "d%d/main.iron" % self.n
        d = os.path.join(self.root, os.path.dirname(rel))
        os.makedirs(d, exist_ok=True)
        for name, body in (files or {}).items():
            with open(os.path.join(d, name), "w") as f:
                f.write(body)
        # What is asked is the names, not the raw memory behind them (E0374).
        if files is None:
            with open(os.path.join(d, "iron.toml"), "w") as f:
                f.write('[package]\nname = "vis"\nversion = "0.1.0"\nborrow_check = "off"\n')
        with open(os.path.join(self.root, rel), "w") as f:
            f.write(text)
        return rel

    def open(self, text, rel=None, files=None):
        rel = self.write(text, rel, files)
        self.c.open(rel)
        self.c.diagnostics(rel)
        return rel

    def open_path(self, path):
        """A file outside the root (a library file), under its own URI."""
        uri = Path(path).as_uri()
        text = Path(path).read_text()
        self.c.texts[uri] = text
        self.c.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "iron", "version": 1, "text": text}})
        return uri

    def pos(self, rel, needle, offset=0):
        if rel.startswith("file://"):
            text = self.c.texts[rel]
            i = text.index(needle) + offset
            return {"textDocument": {"uri": rel},
                    "position": {"line": text.count("\n", 0, i),
                                 "character": i - (text.rfind("\n", 0, i) + 1)}}
        return self.c.at(rel, needle, offset)

    def complete(self, rel, needle, offset):
        return labels(self.c.request("textDocument/completion", self.pos(rel, needle, offset)))

    def hover(self, rel, needle, offset=0):
        return hover_text(self.c.request("textDocument/hover", self.pos(rel, needle, offset)))

    def definition(self, rel, needle, offset=0):
        return locations(self.c.request("textDocument/definition", self.pos(rel, needle, offset)))

    def close(self):
        try:
            self.c.request("shutdown", None, wait=10)
            self.c.notify("exit", None)
        except Exception:
            pass
        self.c.proc.kill()
        self.c.proc.wait()


class Checks:
    def __init__(self):
        self.failures = []
        self.count = 0

    def __call__(self, ok, what):
        self.count += 1
        if not ok:
            self.failures.append(what)
            print("FAIL " + what, flush=True)
        return ok


def in_file(locs, stem):
    return len(locs) == 1 and target_uri(locs[0]).endswith("/stdlib/%s.iron" % stem)


def in_doc(locs, s, rel):
    return len(locs) == 1 and target_uri(locs[0]) == s.c.uri(rel)


# ── Rule A: private to the standard library ─────────────────────────────

def library_private(s, check, totals, part=0, parts=1):
    private_decls, private_fields = table()
    decls, objects = inventory()
    private = set(private_fields)
    seen_decls, seen_fields = set(), set()
    asked = 0
    for stem in sorted(objects):
        module = module_of(stem)
        lines, fields, names = [], [], []
        for obj, arity, _, ofields in objects[stem]:
            if obj in TASK_TYPES or not any((obj, f) in private for f, _ in ofields):
                continue
            args = "[" + ", ".join(["Int"] * arity) + "]" if arity else ""
            for field, _ in ofields:
                needle = "probe_%d(x" % len(lines)
                lines.append("func probe_%d(x: %s%s) { val probe_v = x.%s }"
                             % (len(lines), obj, args, field))
                fields.append((needle, obj, field, (obj, field) in private))
        for name, _ in decls[stem]:
            if name in private_decls:
                needle = "probe_%d()" % len(lines)
                lines.append("func probe_%d() { val probe_v = %s }" % (len(lines), name))
                names.append((needle, name))
        if not lines:
            continue
        head = "import %s\n" % module if module else ""
        started = time.time()
        rel = s.open(head + "\n".join(lines) + "\nfunc main() {}\n")
        text = s.c.texts[rel]
        for needle, obj, field, hidden in fields:
            if hidden:
                seen_fields.add((obj, field))
            asked += 1
            if asked % parts != part:
                continue
            line_start = text.index(needle)
            dot = text.index("= x.", line_start) + 4
            at = dot - line_start
            offered = field in s.complete(rel, needle, at)
            h = s.hover(rel, needle, at + 1)
            d = s.definition(rel, needle, at + 1)
            what = "%s.%s (%s.iron)" % (obj, field, stem)
            if hidden:
                totals["private fields"] += 1
                check(not offered, "private field %s is offered after `x.`" % what)
                check(h is None, "private field %s has a hover: %r" % (what, h))
                check(not d, "private field %s has a definition: %r" % (what, d))
            else:
                totals["other fields"] += 1
                check(offered, "field %s is not offered after `x.`" % what)
                check(h is not None and field in h, "field %s has no hover: %r" % (what, h))
                check(in_file(d, stem), "field %s: definition not in %s.iron: %r" % (what, stem, d))
        for needle, name in names:
            seen_decls.add(name)
            asked += 1
            if asked % parts != part:
                continue
            totals["private names"] += 1
            line_start = text.index(needle)
            at = text.index("= " + name, line_start) + 2 - line_start
            check(name not in s.complete(rel, needle, at + len(name)),
                  "private name %s (%s.iron) is offered" % (name, stem))
            h = s.hover(rel, needle, at + 1)
            check(h is None, "private name %s (%s.iron) has a hover: %r" % (name, stem, h))
            d = s.definition(rel, needle, at + 1)
            check(not d, "private name %s (%s.iron) has a definition: %r" % (name, stem, d))
        totals["seconds " + stem] = round(time.time() - started, 1)
    check(seen_decls == set(private_decls),
          "listed names not exercised: %s" % sorted(set(private_decls) - seen_decls))
    check(seen_fields == private,
          "listed fields not exercised: %s" % sorted(private - seen_fields))


# ── Rule B: hidden by a missing import ──────────────────────────────────

def http_types():
    code = strip((LIB / "http.iron").read_text())
    out = []
    for m in re.finditer(r'^(?:pub\s+)?(?:(?:threadsafe|nocopy)\s+)*(object|enum|interface)\s+'
                         r'(\w+)(\[[^\]]*\])?', code, re.M):
        arity = m.group(3).count(",") + 1 if m.group(3) else 0
        out.append((m.group(2), arity))
    return out


def unimported(s, check, totals):
    types = http_types()
    check(any(n == "HttpRequest" for n, _ in types), "http.iron inventory is empty")
    lines = []
    for i, (name, arity) in enumerate(types):
        args = "[" + ", ".join(["Int"] * arity) + "]" if arity else ""
        lines.append("func probe_%d(x: %s%s) {}" % (i, name, args))
    body = "\n".join(lines) + "\nfunc main() {}\n"
    hidden = s.open("import websocket\n" + body)
    shown = s.open("import websocket\nimport http\n" + body)
    for i, (name, _) in enumerate(types):
        needle = "probe_%d(x: " % i
        at = len(needle)
        totals["http types"] += 1
        check(name not in s.complete(hidden, needle, at + len(name)),
              "%s is offered under `import websocket` alone" % name)
        h = s.hover(hidden, needle, at + 1)
        check(h is None, "%s has a hover under `import websocket` alone: %r" % (name, h))
        d = s.definition(hidden, needle, at + 1)
        check(not d, "%s has a definition under `import websocket` alone: %r" % (name, d))
        check(name in s.complete(shown, needle, at + len(name)),
              "%s is not offered with `import http`" % name)
        h = s.hover(shown, needle, at + 1)
        check(h is not None and name in h, "%s has no hover with `import http`: %r" % (name, h))
        check(in_file(s.definition(shown, needle, at + 1), "http"),
              "%s: no definition in http.iron with `import http`" % name)

    # Written in other places a type goes: an array, an optional.
    for rel, visible in ((hidden, False), (shown, True)):
        text = "func probe_a(x: [HttpRequest], y: HttpRequest?) {}\n"
        # appended as a second document of its own, to keep `rel` intact
        r = s.open(s.c.texts[rel].split("\n")[0] + "\n" +
                   ("import http\n" if visible else "") + text + "func main() {}\n")
        for needle in ("[HttpRequest]", "HttpRequest?"):
            off = 1 if needle.startswith("[") else 0
            h = s.hover(r, needle, off + 1)
            d = s.definition(r, needle, off + 1)
            if visible:
                check(h is not None and in_file(d, "http"), "%s with `import http`: %r %r" % (needle, h, d))
            else:
                check(h is None and not d, "%s under `import websocket` alone: %r %r" % (needle, h, d))

    # A patch of a type the program cannot name (E0254).
    patch = ("patch object HttpConnection {\n    func hello() {}\n}\n"
             "func probe_t(x: HttpConn) {}\n"
             "func main() {\n    val q = HttpConn\n}\n")
    for heads, visible in (("import websocket\n", False), ("import websocket\nimport http\n", True)):
        r = s.open(heads + patch)
        in_type = "HttpConnection" in s.complete(r, "x: HttpConn", len("x: HttpConn"))
        in_expr = "HttpConnection" in s.complete(r, "q = HttpConn", len("q = HttpConn"))
        what = "with `import http`" if visible else "under `import websocket` alone"
        check(in_type == visible, "patched HttpConnection in a type position %s: offered=%s"
              % (what, in_type))
        check(in_expr == visible, "patched HttpConnection in an expression %s: offered=%s"
              % (what, in_expr))

    # The import of another file of the package counts (manual 5.9).
    pkg = s.open("func probe_p(x: HttpRequest) {}\nfunc main() {}\n", rel="pkg/src/main.iron",
                 files={"../iron.toml": '[package]\nname = "vis"\nversion = "0.1.0"\n',
                        "other.iron": "import websocket\nimport http\n\nfunc other() {}\n"})
    check("HttpRequest" in s.complete(pkg, "x: HttpRequest", len("x: HttpRequest")),
          "HttpRequest is not offered when another file of the package imports http")
    check(s.hover(pkg, "x: HttpRequest", 4) is not None,
          "HttpRequest has no hover when another file of the package imports http")
    check(in_file(s.definition(pkg, "x: HttpRequest", 4), "http"),
          "HttpRequest: no definition when another file of the package imports http")


# ── Direct cases and controls ───────────────────────────────────────────

ATOMIC = ("import atomic\n\n"
          "func main() {\n"
          "    val a = AtomicInt.new(0)\n"
          "    val c = a.cell\n"
          "    println(\"{a.get()}\")\n"
          "}\n")


def atomic_checks(s, check, rel, when):
    got = s.complete(rel, "a.cell", 2)
    check("cell" not in got, "`a.` offers cell %s" % when)
    check("get" in got, "`a.` does not offer get %s (%s)" % (when, sorted(got)[:10]))
    h = s.hover(rel, "a.cell", 3)
    check(h is None, "hover on a.cell %s: %r" % (when, h))
    check(not s.definition(rel, "a.cell", 3), "definition on a.cell %s" % when)
    check(s.hover(rel, "a.get", 3) is not None, "no hover on a.get %s" % when)
    check(in_file(s.definition(rel, "a.get", 3), "atomic"), "no definition of a.get %s" % when)
    check(s.hover(rel, "AtomicInt.new", 2) is not None, "no hover on AtomicInt %s" % when)
    check(in_file(s.definition(rel, "AtomicInt.new", 2), "atomic"),
          "no definition of AtomicInt %s" % when)
    check("cell" not in s.complete(rel, "AtomicInt.new", len("AtomicInt.")),
          "`AtomicInt.` offers cell %s" % when)


def private_calls(s, check):
    def signature(rel, call):
        pos = s.pos(rel, call, call.index("(") + 1)
        result = s.c.request("textDocument/signatureHelp", pos)
        return [sig["label"] for sig in (result or {}).get("signatures", [])]

    rel = s.open("import json\nimport atomic\n"
                 "func main() {\n"
                 '    val ok = json_validate_blocks("[]", 8)\n'
                 "    val a = AtomicInt.new(0)\n"
                 "    val c = a.cell\n"
                 "    val k = AtomicInt(c)\n"
                 "    val bad = AtomicInt(0)\n"
                 "}\n")
    for call in ("json_validate_blocks(", "AtomicInt(c)", "AtomicInt(0)"):
        check(not signature(rel, call), "signature for library-private call " + call)
    check(signature(rel, "AtomicInt.new("), "missing public factory signature")
    hints = s.c.request("textDocument/inlayHint", {
        "textDocument": {"uri": s.c.uri(rel)},
        "range": {"start": {"line": 0, "character": 0}, "end": {"line": 9, "character": 0}}})
    names = [hint["label"] for hint in hints or []]
    check("v:" in names, "missing public factory hint")
    for label in ("text:", "max_depth:", "cell:"):
        check(label not in names, "library-private parameter hint " + label)

    rel = s.open("func json_validate_blocks(x: Int) -> Int { return x }\n"
                 "func main() { val own = json_validate_blocks(1) }\n")
    check(signature(rel, "json_validate_blocks(1)"), "missing signature for a user function")


def direct(s, check):
    # json: four private helpers start with json_val.
    rel = s.open("import json\n\nfunc main() {\n    val b = json_val\n}\n")
    got = s.complete(rel, "json_val", len("json_val"))
    check("json_validate_blocks" not in got, "json_val offers json_validate_blocks (%s)" % sorted(got))
    check("json_validate_repeated_spans" in got,
          "json_val does not offer json_validate_repeated_spans, which is not private (%s)"
          % sorted(got))
    rel = s.open("import json\n\nfunc main() {\n    val p = JSON_POW10[0]\n}\n")
    check(s.hover(rel, "JSON_POW10", 2) is None, "hover on JSON_POW10")
    check(not s.definition(rel, "JSON_POW10", 2), "definition on JSON_POW10")

    # StringBuilder needs no import. None of its three fields is offered
    # (#2541: a length written by hand made bytes() read past the buffer);
    # len() is.
    rel = s.open("func probe(s: StringBuilder) {\n    val d = s.data\n    val n = s.length\n"
                 "    val c = s.capacity\n}\nfunc main() {}\n")
    got = s.complete(rel, "s.data", 2)
    for field in ("data", "length", "capacity"):
        check(field not in got, "`s.` offers StringBuilder.%s" % field)
        check(s.hover(rel, "s." + field, 3) is None, "hover on StringBuilder.%s" % field)
        check(not s.definition(rel, "s." + field, 3), "definition on StringBuilder.%s" % field)
    check("len" in got, "`s.` does not offer StringBuilder.len (%s)" % sorted(got)[:10])

    # The program's own names, spelled like the library's private ones.
    rel = s.open("object Mine {\n    val handle: Int\n    val inner: Int\n}\n\n"
                 "func json_validate_blocks() -> Int { return 1 }\n\n"
                 "func main() {\n    val m = Mine(1, 2)\n    val h = m.handle\n"
                 "    val i = m.inner\n    val v = json_validate_blocks()\n}\n")
    got = s.complete(rel, "m.handle", 2)
    check("handle" in got and "inner" in got, "the program's Mine fields are not offered (%s)" % got)
    for needle in ("m.handle", "m.inner"):
        check(s.hover(rel, needle, 3) is not None, "no hover on the program's %s" % needle)
        check(in_doc(s.definition(rel, needle, 3), s, rel),
              "no definition of the program's %s" % needle)
    check("json_validate_blocks" in s.complete(rel, "= json_validate_blocks", len("= json_val")),
          "the program's json_validate_blocks is not offered")
    check(s.hover(rel, "= json_validate_blocks", 3) is not None,
          "no hover on the program's json_validate_blocks")
    check(in_doc(s.definition(rel, "= json_validate_blocks", 3), s, rel),
          "no definition of the program's json_validate_blocks")

    # websocket alone: http's statics and constructors in an expression.
    rel = s.open("import websocket\n\nfunc main() {\n    val r = HttpRequest.parse(\"\")\n"
                 "    val g = Http.get(\"x\")\n}\n")
    for needle in ("HttpRequest.parse", "Http.get"):
        check(s.hover(rel, needle, 2) is None, "hover on %s under websocket alone" % needle)
        check(not s.definition(rel, needle, 2), "definition on %s under websocket alone" % needle)


def second_document(s, check):
    """The answers do not depend on what was analyzed before (the library's
    file registry is per thread)."""
    a = s.open(ATOMIC)
    atomic_checks(s, check, a, "at first")
    for text in ("func main() {\n    println(\"x\")\n}\n",
                 "import json\nimport http\n\nfunc main() {\n    println(\"x\")\n}\n"):
        s.open(text)
    atomic_checks(s, check, a, "after two other documents")
    # The other order: the others first, then a fresh atomic document.
    s.open("import math\n\nfunc main() {\n    println(\"x\")\n}\n")
    b = s.open(ATOMIC)
    atomic_checks(s, check, b, "after a document importing math")


def library_document(s, check):
    """A library file opened as the document (the user followed a
    definition into it): its own uses of private fields answer."""
    rel = s.open(ATOMIC)
    locs = s.definition(rel, "AtomicInt.new", 2)
    if not check(in_file(locs, "atomic"), "cannot find atomic.iron: %r" % locs):
        return
    # `file:///D:/x` is `D:\x` on Windows, not `/D:/x`.
    path = Path(url2pathname(urlparse(target_uri(locs[0])).path))
    uri = s.open_path(path)
    text = s.c.texts[uri]
    m = re.search(r"self\.cell\b", text)
    if not check(m is not None, "atomic.iron has no use of self.cell"):
        return
    needle = text[m.start():m.end() + 1]
    h = s.hover(uri, needle, len("self.") + 1)
    check(h is not None and "cell" in h, "hover on self.cell inside atomic.iron: %r" % h)
    d = s.definition(uri, needle, len("self.") + 1)
    check(len(d) == 1, "definition of self.cell inside atomic.iron: %r" % d)
    check("cell" in s.complete(uri, needle, len("self.")),
          "`self.` inside atomic.iron does not offer cell")


def main():
    if len(sys.argv) not in (2, 4):
        print(__doc__)
        return 2
    ironls = os.path.abspath(sys.argv[1])
    part, parts = (int(sys.argv[2]) - 1, int(sys.argv[3])) if len(sys.argv) == 4 else (0, 1)
    check = Checks()
    totals = {"private fields": 0, "other fields": 0, "private names": 0, "http types": 0}
    with tempfile.TemporaryDirectory(prefix="iron-lsp-vis-") as tmp:
        s = Session(ironls, os.path.realpath(tmp))
        try:
            if part == 0:
                direct(s, check)
                private_calls(s, check)
                second_document(s, check)
                library_document(s, check)
                unimported(s, check, totals)
            library_private(s, check, totals, part, parts)
        finally:
            s.close()
    print("totals: %s" % ", ".join("%s %s" % kv for kv in totals.items()))
    if check.failures:
        print("stdlib_visibility FAIL: %d of %d checks (first: %s)"
              % (len(check.failures), check.count, check.failures[0]))
        return 1
    print("stdlib_visibility OK: %d checks" % check.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
