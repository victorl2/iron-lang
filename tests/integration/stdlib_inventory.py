"""The standard library as tests/integration/stdlib_private.py and
tests/lsp/smoke/stdlib_visibility.py read it: the list of what it keeps to
itself (src/analyzer/stdlib_private.c) and the declarations of its files.
Importing this module runs nothing."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "src/stdlib"
# Modules that need an import (manual 5.9); the other files are always there.
MODULES = ("math io time log hint os atomic net http websocket url json crypto "
           "encoding mysql ml raylib decimal compress binary csv regex image sqlite").split()
# The representation of a task: a program cannot name these types at all
# (E0202, "task handles can only be created by spawn").
TASK_TYPES = {"IronTaskTicket", "IronTaskHandle"}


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
    # tls.iron (TlsError) has no import of its own: it comes with http, and
    # time_zones.iron (the zone table) with time, sqlite_sql.iron with sqlite.
    # image_png.iron and the other formats are parts of image.
    module = ("ml" if stem.startswith("ml") else "http" if stem == "tls"
              else "time" if stem == "time_zones"
              else "image" if stem.startswith("image_")
              else "sqlite" if stem == "sqlite_sql"
              else "regex" if stem.startswith("regex_") else stem)
    return module if module in MODULES else None
