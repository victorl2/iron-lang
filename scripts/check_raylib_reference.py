#!/usr/bin/env python3
"""Check the hand-written raylib reference pages against the binding.

The pages under docs/site/content/raylib-reference/ have no generator, so
nothing but this script compares them with src/stdlib/raylib.iron.

  check_raylib_reference.py [--repo DIR] [--released-binding FILE]
                            [--main-binding FILE] [--fix-links] [--json FILE]
      1. every entry heading (### `Type.method(args) -> T` {#anchor}) names
         methods, types, enums or constants that exist in the RELEASED binding,
         with the parameters and return type it shows;
      2. every public method, type, enum and constant of the released binding
         is named by some entry: in its heading, or in code font in its text;
      3. every "Iron source" link of a released entry names the release tag
         (.../blob/<tag>/src/stdlib/raylib.iron#L<n>) and points, in the
         RELEASED binding, at a declaration the entry documents. A file at a
         tag never moves, so these links stay right until the next release;
         --fix-links rewrites them then (docs/dev/site-and-releases.md). The
         link of an entry marked unreleased points at main and is rewritten
         by --fix-links but not judged: main's lines move with every edit;
      4. every other link into the repository names a file that exists.

  check_raylib_reference.py --blocks IRON [--build] [--full] [PAGE...]
      5. every ```iron block, wrapped the way scripts/test_doc_examples.sh
         wraps it (import raylib; bare statements inside func main), is
         type-checked with `IRON check` (and built with --build). Blocks under
         a doctest-skip directive are counted, not compiled. Pages are read
         through scripts/released_docs.py view, so text marked unreleased is
         left out; --full reads them as written, for a build of main.

--released-binding defaults to `git show <latest tag>:src/stdlib/raylib.iron`,
--main-binding to the working tree's file. Exit status 1 when a check fails.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HEADING = re.compile(r"^### `?(.*?)`?(?:\s*[*(][^`{]*)?(?:\s*\{#([^}]+)\})?\s*$")
IRON_LINK = re.compile(r"https://github\.com/victorl2/iron-lang/blob/([^/]+)/src/stdlib/raylib\.iron#L(\d+)")
REPO_LINK = re.compile(r"https://github\.com/victorl2/iron-lang/(?:blob|tree)/main/([^)#\s\"'>`]+)")
FUNC = re.compile(r"^\s*(?:(readonly|static|mut)\s+)?func\s+([A-Za-z_0-9]+)\s*(\(.*?)\s*\{\s*\}?\s*$")


# ── the binding ──────────────────────────────────────────────────────────

def split_top(text: str, sep: str = ",") -> list[str]:
    """Split on sep outside (), [] and {}."""
    parts, depth, cur = [], 0, ""
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == sep and depth == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        parts.append(cur)
    return [p.strip() for p in parts]


def read_call(text: str):
    """`name(args) -> ret` with balanced parentheses: (head, args or None, ret or None)."""
    i = text.find("(")
    if i < 0:
        head, _, ret = text.partition("->")
        return head.strip(), None, (ret.strip() or None)
    depth, j = 0, i
    while j < len(text):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if depth == 0:
                break
        j += 1
    rest = text[j + 1:].strip()
    ret = rest[2:].strip() if rest.startswith("->") else None
    return text[:i].strip(), text[i + 1:j], ret


def norm_type(t: str | None) -> str:
    return re.sub(r"\s+", "", t or "")


class Binding:
    def __init__(self, text: str):
        self.objects: dict[str, dict] = {}    # name -> {line, fields:[(n,t)]}
        self.enums: dict[str, dict] = {}      # name -> {line, variants}
        self.methods: dict[tuple[str, str], dict] = {}
        self.consts: dict[str, int] = {}
        self.funcs: dict[str, dict] = {}
        cur = None  # (kind, name)
        joined, start = "", 0   # a declaration that runs over several lines
        for no0, raw in enumerate(text.split("\n"), 1):
            line = re.sub(r"\s--(\s.*)?$", "", raw).rstrip() if not raw.lstrip().startswith("--") else ""
            if not line.strip() or line.lstrip().startswith("//"):
                continue
            if joined:
                joined += " " + line.strip()
                if joined.count("(") > joined.count(")"):
                    continue
                line, no, joined = joined, start, ""
            elif re.match(r"^\s*(?:(?:readonly|static|mut)\s+)?func\b", line) and line.count("(") > line.count(")"):
                joined, start = line, no0
                continue
            else:
                no = no0
            if cur is None:
                m = re.match(r"^(?:(?:nocopy|pub|threadsafe)\s+)*object\s+(\w+)\s*\{(\})?", line)
                if m:
                    self.objects[m.group(1)] = {"line": no, "fields": []}
                    cur = None if m.group(2) else ("object", m.group(1))
                    continue
                m = re.match(r"^patch\s+object\s+(\w+)\s*\{", line)
                if m:
                    cur = ("patch", m.group(1))
                    continue
                m = re.match(r"^enum\s+(\w+)\s*\{", line)
                if m:
                    self.enums[m.group(1)] = {"line": no, "variants": []}
                    cur = ("enum", m.group(1))
                    continue
                m = re.match(r"^val\s+(\w+)\b", line)
                if m:
                    self.consts[m.group(1)] = no
                    continue
                m = FUNC.match(line)
                if m and not raw.startswith(" "):
                    self.funcs[m.group(2)] = {"line": no}
                    continue
                continue
            if line.startswith("}"):
                cur = None
                continue
            kind, name = cur
            if kind == "object":
                m = re.match(r"^\s+(?:val|var)\s+(\w+)\s*:\s*(.+)$", line)
                if m:
                    self.objects[name]["fields"].append((m.group(1), m.group(2).strip()))
            elif kind == "enum":
                m = re.match(r"^\s+(\w+)", line)
                if m:
                    self.enums[name]["variants"].append(m.group(1))
            elif kind == "patch":
                m = FUNC.match(line)
                if m:
                    params = []
                    _, fargs, fret = read_call("f" + m.group(3))
                    for p in split_top(fargs or ""):
                        if ":" in p:
                            pn, pt = p.split(":", 1)
                            params.append((pn.strip(), pt.strip()))
                    self.methods[(name, m.group(2))] = {
                        "line": no, "static": m.group(1) == "static",
                        "params": params, "ret": (fret or "").strip()}

    def public_methods(self):
        return {k: v for k, v in self.methods.items() if not k[1].startswith("_")}


# ── the pages ────────────────────────────────────────────────────────────

class Entry:
    def __init__(self, page: str, line: int, heading: str, anchor: str | None):
        self.page, self.line, self.heading, self.anchor = page, line, heading, anchor
        self.body: list[tuple[int, str]] = []
        self.names: list[dict] = []   # parsed pieces


def parse_pages(files: list[Path]) -> list[Entry]:
    entries = []
    for f in files:
        cur = None
        fence = False
        for no, line in enumerate(f.read_text(encoding="utf-8").split("\n"), 1):
            if line.startswith("```"):
                fence = not fence
            if not fence:
                m = HEADING.match(line)
                if m:
                    cur = Entry(f.name, no, m.group(1), m.group(2))
                    entries.append(cur)
                    continue
                if line.startswith("## "):
                    cur = None
                    continue
            if cur is not None:
                cur.body.append((no, line))
    return entries


def parse_params(text: str) -> list[tuple[str, str | None]]:
    """`a, b: T, c` -> [(a, T), (b, T), (c, None)]: a type covers the untyped
    names written just before it, as the pages write `p1, p2, p3: Vector3`."""
    out: list[list] = []
    pending: list[int] = []
    for p in split_top(text):
        if not p:
            continue
        if ":" in p:
            n, t = p.split(":", 1)
            out.append([n.strip(), t.strip()])
            pending = []   # `a, b: T` may or may not type a: not compared
        else:
            out.append([p.strip(), None])
            pending.append(len(out) - 1)
    return [(n, t) for n, t in out]


def split_pieces(h: str) -> list[str]:
    """Split a heading on ` / ` outside parentheses."""
    parts, depth, cur, i = [], 0, "", 0
    while i < len(h):
        ch = h[i]
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if depth == 0 and h.startswith(" / ", i):
            parts.append(cur)
            cur = ""
            i += 3
            continue
        cur += ch
        i += 1
    parts.append(cur)
    return [p.strip() for p in parts if p.strip()]


def parse_heading(entry: Entry, b: Binding) -> None:
    """The things a heading names. The pages abbreviate: `Draw.rectangle_gradient_v
    / _h / _ex`, `Draw.rectangle_lines / lines_ex`, `image.crop / resize`,
    `Window.get_monitor_* (position / width / physical_*)`. A short name is
    resolved against the binding: the previous full name's leading words plus
    the short name, longest prefix first."""
    h = entry.heading.strip()
    if entry.names:
        return
    m = re.match(r"^(object|enum)\s+(\w+)$", h)
    if m:
        entry.names = [{"kind": m.group(1), "type": m.group(2)}]
        return
    if re.match(r"^[A-Z][A-Z0-9_]*(\s*,\s*[A-Z][A-Z0-9_]*)*$", h):
        entry.names = [{"kind": "const", "name": n.strip()} for n in h.split(",")]
        return
    m = re.match(r"^(\w+)\.(\w+)_\*\s*\((.*)\)$", h)
    if m:
        typ, prefix = m.group(1), m.group(2)
        for item in split_pieces(m.group(3)):
            if item.endswith("*"):
                stem = prefix + "_" + item.rstrip("*")
                found = [n for (t, n) in b.methods if t == typ and n.startswith(stem)]
                for n in found or [stem + "*"]:
                    entry.names.append({"kind": "method", "type": typ, "name": n, "params": None, "ret": None})
            else:
                entry.names.append({"kind": "method", "type": typ, "name": prefix + "_" + item,
                                    "params": None, "ret": None})
        return
    last_type, last_name = None, None
    for piece in split_pieces(h):
        head, args, ret = read_call(piece)
        m = re.match(r"^(?:(\w+)\.)?(\w+)$", head)
        if not m:
            entry.names.append({"kind": "unparsed", "text": piece})
            continue
        typ, name = m.groups()
        if typ is None and name[0].isupper() and args is not None and last_type is None:
            # `Vector4(x: Float32, ...) -> Vector4`: a constructor
            entry.names.append({"kind": "ctor", "type": name, "params": parse_params(args), "ret": ret})
            last_type = name
            continue
        if typ is not None and typ[0].islower():
            # `image.crop`: an instance written with a lower-case receiver
            cap = typ[0].upper() + typ[1:]
            typ = cap if cap in b.objects else typ
        if typ is None:
            typ = last_type
        if (typ, name) not in b.methods and last_name is not None:
            words = last_name.split("_")
            for k in range(len(words), 0, -1):
                cand = "_".join(words[:k]) + "_" + name.lstrip("_")
                if (typ, cand) in b.methods:
                    name = cand
                    break
        else:
            last_name = name
        last_type = typ
        entry.names.append({"kind": "method", "type": typ, "name": name,
                            "params": None if args is None else parse_params(args), "ret": ret})


def compare_method(piece: dict, decl: dict) -> list[str]:
    """What a heading piece says that the declaration does not."""
    diffs = []
    typ = piece["type"]
    dparams = decl["params"]
    if piece["params"] is not None:
        doc = piece["params"]
        if any(n == "..." for n, _ in doc):
            return diffs   # `Draw.sphere_wires(...)`: the page elides the list
        # The pages write the receiver as the first parameter of an instance
        # method (`Rectangle.collides(rect: Rectangle, other: Rectangle)`).
        if len(doc) == len(dparams) + 1 and not decl["static"] and \
                (doc[0][1] is None or doc[0][1].lstrip("?") == typ):
            doc = doc[1:]
        if len(doc) != len(dparams):
            diffs.append("parameters: page shows %d (%s), binding has %d (%s)" % (
                len(piece["params"]), ", ".join(n for n, _ in piece["params"]),
                len(dparams), ", ".join("%s: %s" % p for p in dparams)))
        else:
            for (dn, dt), (bn, bt) in zip(doc, dparams):
                if dn != bn:
                    piece.setdefault("renamed", []).append("%s (binding: %s)" % (dn, bn))
                if dt is not None and norm_type(dt.lstrip("?")) != norm_type(bt):
                    diffs.append("parameter %s: page says %s, binding says %s: %s" % (dn, dt.lstrip("?"), bn, bt))
    if piece["ret"] is not None and norm_type(piece["ret"]) != norm_type(decl["ret"]):
        diffs.append("return type: page says %s, binding says %s" % (piece["ret"], decl["ret"] or "nothing"))
    return diffs


def released_tag(repo: Path) -> str:
    r = subprocess.run(["git", "describe", "--first-parent", "--tags", "--match",
                        "v[0-9]*.[0-9]*.[0-9]*", "--abbrev=0"], cwd=repo, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("check_raylib_reference: no release tag reachable")
    return r.stdout.strip()


def released_view(repo: Path, f: Path) -> str:
    script = repo / "scripts" / "released_docs.py"
    if not script.is_file():
        return f.read_text(encoding="utf-8")
    r = subprocess.run([sys.executable, str(script), "view", "--keep-lines", str(f)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("released_docs.py view failed for %s: %s" % (f, r.stderr))
    return r.stdout


# ── checks 1 to 4 ────────────────────────────────────────────────────────

def check_static(args) -> int:
    repo = Path(args.repo).resolve()
    ref = Path(args.reference).resolve() if args.reference else repo / "docs" / "site" / "content" / "raylib-reference"
    files = sorted(ref.glob("*.md"))
    if args.released_binding:
        rel_text = Path(args.released_binding).read_text(encoding="utf-8")
    else:
        tag = released_tag(repo)
        rel_text = subprocess.run(["git", "show", tag + ":src/stdlib/raylib.iron"], cwd=repo,
                                  capture_output=True, text=True, check=True).stdout
    main_path = Path(args.main_binding) if args.main_binding else repo / "src" / "stdlib" / "raylib.iron"
    main_text = main_path.read_text(encoding="utf-8")
    rel, main = Binding(rel_text), Binding(main_text)

    # Headings are judged against the release in the released view of each
    # page (text marked unreleased is not published), links in the full text.
    view_dir = Path(tempfile.mkdtemp(prefix="raylib-ref-view-"))
    view_files = []
    for f in files:
        v = view_dir / f.name
        v.write_text(released_view(repo, f), encoding="utf-8")
        view_files.append(v)
    rel_entries = parse_pages(view_files)
    all_entries = parse_pages(files)
    report = {"missing": [], "signature": [], "unparsed": [], "undocumented_methods": [],
              "undocumented_types": [], "renamed": [], "undocumented_enums": [], "undocumented_consts": [],
              "stale_links": [], "no_source_link": [], "dead_repo_links": [], "no_test_link": []}

    documented_m, documented_t, documented_e, documented_c = set(), set(), set(), set()
    for e in rel_entries:
        parse_heading(e, rel)
        for p in e.names:
            where = "%s:%d" % (e.page, e.line)
            if p["kind"] == "unparsed":
                report["unparsed"].append([where, e.heading])
            elif p["kind"] == "object":
                if p["type"] in rel.objects:
                    documented_t.add(p["type"])
                else:
                    report["missing"].append([where, "object " + p["type"], e.heading])
            elif p["kind"] == "enum":
                if p["type"] in rel.enums:
                    documented_e.add(p["type"])
                else:
                    report["missing"].append([where, "enum " + p["type"], e.heading])
            elif p["kind"] == "const":
                if p["name"] in rel.consts:
                    documented_c.add(p["name"])
                else:
                    report["missing"].append([where, "constant " + p["name"], e.heading])
            elif p["kind"] == "ctor":
                obj = rel.objects.get(p["type"])
                if obj is None:
                    report["missing"].append([where, "object " + p["type"], e.heading])
                    continue
                documented_t.add(p["type"])
                fields = [f for f in obj["fields"]]
                doc = p["params"]
                if any(".." in dn for dn, _ in doc):
                    continue   # `Matrix(m0..m15: Float32)`
                if len(doc) != len(fields):
                    report["signature"].append([where, p["type"] + "(...)",
                        "constructor: page shows %d arguments, the object has %d fields (%s)" % (
                            len(doc), len(fields), ", ".join("%s: %s" % f for f in fields))])
                else:
                    for (dn, dt), (fn, ft) in zip(doc, fields):
                        if dn != fn or (dt is not None and norm_type(dt.lstrip("?")) != norm_type(ft)):
                            report["signature"].append([where, p["type"] + "(...)",
                                "constructor argument %s: %s, field is %s: %s" % (dn, (dt or "").lstrip("?"), fn, ft)])
            else:
                key = (p["type"], p["name"])
                decl = rel.methods.get(key)
                if decl is None:
                    report["missing"].append([where, "%s.%s" % key, e.heading])
                    continue
                documented_m.add(key)
                for d in compare_method(p, decl):
                    report["signature"].append([where, "%s.%s" % key, d])
                if p.get("renamed"):
                    report["renamed"].append([where, "%s.%s" % key, ", ".join(p["renamed"])])

    # A name written in code font in an entry's text also documents it:
    # "`get_wheel_move_v()` returns Vector2 for 2D wheels".
    mention = re.compile(r"`(?:([A-Za-z]\w*)\.)?(\w+)(?:\([^`]*\))?`")
    for e in rel_entries:
        types = {p.get("type") for p in e.names if p.get("type")}
        fence = False
        for _, line in e.body:
            if line.startswith("```"):
                fence = not fence
            if fence:
                continue
            for typ, name in mention.findall(line):
                if typ and (typ, name) in rel.methods:
                    documented_m.add((typ, name))
                elif not typ:
                    for t in types:
                        if (t, name) in rel.methods:
                            documented_m.add((t, name))
                    if name in rel.enums:
                        documented_e.add(name)
                    if name in rel.consts:
                        documented_c.add(name)
                    if name in rel.objects:
                        documented_t.add(name)

    # Types, enums and constants: any word in code font anywhere on a page.
    for v in view_files:
        for span in re.findall(r"`([^`\n]+)`", v.read_text(encoding="utf-8")):
            for word in re.findall(r"[A-Za-z_]\w*", span):
                if word in rel.enums:
                    documented_e.add(word)
                if word in rel.consts:
                    documented_c.add(word)

    for key, decl in sorted(rel.public_methods().items(), key=lambda kv: kv[1]["line"]):
        if key not in documented_m:
            report["undocumented_methods"].append(["%s.%s" % key, decl["line"]])
    for name, o in rel.objects.items():
        if name not in documented_t and not name.startswith("_") and o["fields"]:
            report["undocumented_types"].append([name, o["line"], len(o["fields"])])
    for name, o in rel.enums.items():
        if name not in documented_e:
            report["undocumented_enums"].append([name, o["line"]])
    for name, line in rel.consts.items():
        if name not in documented_c:
            report["undocumented_consts"].append([name, line])

    # 3 and 4: links. A released entry links the release tag and is judged
    # against the released binding; an entry marked unreleased links main.
    released_headings = {(e.page, e.heading) for e in rel_entries}
    link_tag = args.link_ref or (released_tag(repo) if not args.released_binding else "main")
    fixes: dict[str, list[tuple[int, str, int, str, int]]] = {}
    for e in all_entries:
        is_released = (e.page, e.heading) in released_headings
        binding, text, ref_name = (rel, rel_text, link_tag) if is_released else (main, main_text, "main")
        binding_lines = text.split("\n")
        parse_heading(e, binding)
        targets = []   # acceptable lines
        for p in e.names:
            if p["kind"] in ("object", "ctor") and p["type"] in binding.objects:
                targets.append(binding.objects[p["type"]]["line"])
            elif p["kind"] == "enum" and p["type"] in binding.enums:
                targets.append(binding.enums[p["type"]]["line"])
            elif p["kind"] == "const" and p["name"] in binding.consts:
                targets.append(binding.consts[p["name"]])
            elif p["kind"] == "method" and (p["type"], p["name"]) in binding.methods:
                targets.append(binding.methods[(p["type"], p["name"])]["line"])
        where = "%s:%d" % (e.page, e.line)
        found_src = found_test = False
        for no, line in e.body:
            for m in IRON_LINK.finditer(line):
                found_src = True
                ref_found, n = m.group(1), int(m.group(2))
                if n not in targets or ref_found != ref_name:
                    at = binding_lines[n - 1].strip() if 0 < n <= len(binding_lines) else "(past the end)"
                    want = targets[0] if targets else None
                    if is_released:
                        report["stale_links"].append(["%s:%d" % (e.page, no), e.heading,
                                                      "%s#L%d" % (ref_found, n), at[:90],
                                                      "%s#L%s" % (ref_name, want)])
                    if want:
                        fixes.setdefault(e.page, []).append((no, ref_found, n, ref_name, want))
            if "Test usage" in line:
                found_test = True
        if not found_src:
            report["no_source_link"].append([where, e.heading])
        if not found_test:
            report["no_test_link"].append([where, e.heading])

    for f in files + [repo / "docs" / "raylib.md"]:
        if not f.is_file():
            continue
        for no, line in enumerate(f.read_text(encoding="utf-8").split("\n"), 1):
            for m in REPO_LINK.finditer(line):
                path = m.group(1).rstrip(".,;")
                if not (repo / path).exists():
                    report["dead_repo_links"].append(["%s:%d" % (f.name, no), path])
            if f.name == "raylib.md":
                for m in re.finditer(r"\]\((\.\./[^)#\s]+|dev/[^)#\s]+)\)", line):
                    if not (f.parent / m.group(1)).exists():
                        report["dead_repo_links"].append(["%s:%d" % (f.name, no), m.group(1)])

    if args.fix_links:
        for page, items in fixes.items():
            path = ref / page
            lines = path.read_text(encoding="utf-8").split("\n")
            for no, old_ref, old, new_ref, new in items:
                lines[no - 1] = lines[no - 1].replace(
                    "blob/%s/src/stdlib/raylib.iron#L%d)" % (old_ref, old),
                    "blob/%s/src/stdlib/raylib.iron#L%d)" % (new_ref, new))
            path.write_text("\n".join(lines), encoding="utf-8")
        print("rewrote %d Iron source links" % sum(len(v) for v in fixes.values()))

    n_entries = len(rel_entries)
    n_pieces = sum(len(e.names) for e in rel_entries)
    print("entries: %d headings naming %d things; released binding: %d public methods, %d objects, %d enums, %d constants"
          % (n_entries, n_pieces, len(rel.public_methods()), len(rel.objects), len(rel.enums), len(rel.consts)))
    titles = {
        "missing": "1a. named by a heading, not in the released binding",
        "signature": "1b. heading differs from the released declaration",
        "unparsed": "1c. headings this script could not read",
        "renamed": "1d. parameter names that differ from the binding's (arguments are positional: not an error)",
        "undocumented_methods": "2a. released public methods no entry names",
        "undocumented_types": "2b. released objects no entry names",
        "undocumented_enums": "2c. released enums no entry names",
        "undocumented_consts": "2d. released constants no entry names",
        "stale_links": "3a. Iron source links that are not the entry's declaration in the release",
        "no_source_link": "3b. entries without an Iron source link",
        "no_test_link": "4a. entries without a Test usage link",
        "dead_repo_links": "4b. links to repository files that do not exist",
    }
    informational = {"no_test_link", "renamed"}
    failed = False
    for key, title in titles.items():
        rows = report[key]
        print("\n== %s: %d" % (title, len(rows)))
        for row in rows[: (None if args.all else 40)]:
            print("   " + " | ".join(str(x) for x in row))
        if len(rows) > 40 and not args.all:
            print("   ... (%d more, --all shows them)" % (len(rows) - 40))
        if rows and key not in informational and not (key.startswith("undocumented") and args.allow_undocumented):
            failed = True
    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=1), encoding="utf-8")
    return 1 if failed else 0


# ── check 5: the code blocks ─────────────────────────────────────────────

SKIP = re.compile(r"^<!--\s*doctest-skip:\s*(.+?)\s*-->\s*$")
MAIN_RE = re.compile(r"^\s*(pub\s+)?func\s+main\s*\(", re.M)
DECL_RE = re.compile(r"^(pub )?(func|object|enum|interface|extern) ", re.M)


def blocks_of(text: str):
    """(start line, body, skip reason or None) for each ```iron block."""
    out = []
    lines = text.split("\n")
    i = 0
    prev = ""
    while i < len(lines):
        t = lines[i].rstrip()
        if t.startswith("```"):
            tag = t[3:]
            j = i + 1
            while j < len(lines) and lines[j].rstrip() != "```":
                j += 1
            if tag == "iron":
                m = SKIP.match(prev.strip())
                out.append((i + 1, "\n".join(lines[i + 1:j]) + "\n", m.group(1) if m else None))
            i = j + 1
            prev = ""
            continue
        prev = t
        i += 1
    return out


def wrap(body: str, imports: list[str]) -> str:
    src = ""
    for mod in imports:
        if not re.search(r"^import %s\b" % re.escape(mod), body, re.M):
            src += "import %s\n" % mod
    if MAIN_RE.search(body):
        return src + body
    if DECL_RE.search(body):
        return src + body + "\nfunc main() {}\n"
    own = [l for l in body.split("\n") if l.startswith("import ")]
    rest = [l for l in body.split("\n") if not l.startswith("import ")]
    return src + "".join(l + "\n" for l in own) + "func main() {\n" + "\n".join(rest) + "\n}\n"


def check_blocks(args) -> int:
    repo = Path(args.repo).resolve()
    ref = repo / "docs" / "site" / "content" / "raylib-reference"
    files = [Path(p) for p in args.pages] or sorted(ref.glob("*.md")) + [repo / "docs" / "raylib.md"]
    work = Path(tempfile.mkdtemp(prefix="raylib-ref-blocks-"))
    env = dict(os.environ)
    totals = {"blocks": 0, "skipped": 0, "ok": 0, "names_only": 0, "wrong": 0, "build_failed": 0}
    results = []
    for f in files:
        text = f.read_text(encoding="utf-8") if args.full else released_view(repo, f)
        m = re.search(r"^<!--\s*doctest-imports:\s*(.*?)\s*-->\s*$", text, re.M)
        imports = m.group(1).split() if m else ["raylib"]
        per = {"blocks": 0, "skipped": 0, "ok": 0, "names_only": 0, "wrong": 0, "build_failed": 0}
        for start, body, skip in blocks_of(text):
            per["blocks"] += 1
            if skip is not None:
                per["skipped"] += 1
                results.append({"page": f.name, "line": start, "status": "skipped", "reason": skip})
                continue
            src = work / ("%s_%d.iron" % (f.stem, start))
            src.write_text(wrap(body, imports), encoding="utf-8")
            r = subprocess.run([args.blocks, "check", str(src)], capture_output=True, text=True,
                               cwd=work, env=env, timeout=300)
            out = r.stdout + r.stderr
            status = "ok"
            codes = re.findall(r"^error\[(E\d+)\]: (.*)$", out, re.M)
            if r.returncode != 0:
                undefined = sorted({re.search(r"'([^']+)'", msg).group(1)
                                    for code, msg in codes if code == "E0200" and "'" in msg})
                others = [(c, msg) for c, msg in codes if c != "E0200"]
                if undefined and not others:
                    status = "names_only"
                else:
                    status = "wrong" if not undefined else "names_and_more"
                results.append({"page": f.name, "line": start, "status": status,
                                "undefined": undefined, "errors": ["%s %s" % o for o in others],
                                "raw": out if not codes else ""})
                per["names_only" if status == "names_only" else "wrong"] += 1
                continue
            if args.build:
                b = subprocess.run([args.blocks, "build", str(src), "-o", str(src.with_suffix(".bin"))],
                                   capture_output=True, text=True, cwd=work, env=env, timeout=900)
                if b.returncode != 0:
                    per["build_failed"] += 1
                    results.append({"page": f.name, "line": start, "status": "build_failed",
                                    "raw": (b.stdout + b.stderr)[-1500:]})
                    continue
                try:
                    src.with_suffix(".bin").unlink()
                except OSError:
                    pass
            per["ok"] += 1
            results.append({"page": f.name, "line": start, "status": "ok"})
        print("%-12s blocks %3d  ok %3d  undeclared names only %3d  other errors %3d  build failed %3d  skipped %3d"
              % (f.name, per["blocks"], per["ok"], per["names_only"], per["wrong"], per["build_failed"], per["skipped"]),
              flush=True)
        for k in totals:
            totals[k] += per[k]
    print("%-12s blocks %3d  ok %3d  undeclared names only %3d  other errors %3d  build failed %3d  skipped %3d"
          % ("TOTAL", totals["blocks"], totals["ok"], totals["names_only"], totals["wrong"],
             totals["build_failed"], totals["skipped"]))
    for r in results:
        if r["status"] in ("wrong", "names_and_more", "build_failed") or (args.all and r["status"] == "names_only"):
            print("\n%s:%d %s" % (r["page"], r["line"], r["status"]))
            if r.get("undefined"):
                print("   undeclared: " + ", ".join(r["undefined"]))
            for e in r.get("errors", []):
                print("   " + e)
            if r.get("raw"):
                print("   " + r["raw"].replace("\n", "\n   "))
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1), encoding="utf-8")
    return 1 if (totals["names_only"] or totals["wrong"] or totals["build_failed"]) else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", default=str(Path(__file__).resolve().parent.parent))
    ap.add_argument("--reference", help="the directory of reference pages (default: the repository's)")
    ap.add_argument("--released-binding")
    ap.add_argument("--main-binding")
    ap.add_argument("--fix-links", action="store_true")
    ap.add_argument("--link-ref", help="the ref released entries link (default: the latest release tag)")
    ap.add_argument("--allow-undocumented", action="store_true",
                    help="list check 2 without failing on it")
    ap.add_argument("--all", action="store_true", help="do not truncate lists")
    ap.add_argument("--json")
    ap.add_argument("--blocks", metavar="IRON", help="check the ```iron blocks with this compiler")
    ap.add_argument("--build", action="store_true", help="with --blocks: also build what type-checks")
    ap.add_argument("--full", action="store_true",
                    help="with --blocks: the pages as written (for a build of main), not their released view")
    ap.add_argument("pages", nargs="*")
    args = ap.parse_args()
    if args.blocks:
        args.blocks = str(Path(args.blocks).resolve())
        return check_blocks(args)
    return check_static(args)


if __name__ == "__main__":
    sys.exit(main())
