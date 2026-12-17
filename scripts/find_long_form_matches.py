#!/usr/bin/env python3
"""Find code written the long way round `try` and a `match` that gives a value.

The sweep of #2038 used this to list candidates; a person decides each one.
It reads `.iron` files line by line (no parser), so it reports shapes, not
proofs:

  return-match   every arm of a statement `match` returns a value: the
                 match can be written `return match ... { P -> value }`
  try            the `Err` arm of a `match` on a Result only returns the
                 error it was given: `try` says the same
  assign-match   a `var` declared just before a `match` whose every arm
                 assigns it: `val x = match ...`
  ok-then-expect `is_ok()` / `is_err()` tested and `expect` called on the
                 same value

Usage: find_long_form_matches.py [--summary] PATH...
"""
import os
import re
import sys

MATCH_RE = re.compile(r"^(\s*)match\s+(.+?)\s*\{\s*$")
ARM_RE = re.compile(r"^\s*(.+?)\s*->\s*(.*)$")
COMMENT_RE = re.compile(r"^\s*(--|//)")
ERR_PAT_RE = re.compile(r"^(?:\w+\.)?Err\((\w+)\)$")
ERR_RET_RE = re.compile(r"^return\s+(?:\w+\.)?Err\((\w+)\)$")
TYPED_ERR_RE = re.compile(r"^val\s+(\w+)\s*:\s*[^=]+=\s*(?:\w+\.)?Err\((\w+)\)$")
VAR_RE = re.compile(r"^\s*var\s+(\w+)\b")


def strip_code(line):
    """The line without string contents and trailing comment."""
    out = []
    in_str = False
    i = 0
    while i < len(line):
        c = line[i]
        if in_str:
            if c == "\\":
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if c == '"':
            in_str = True
            out.append('"')
            i += 1
            continue
        if line.startswith("--", i) or line.startswith("//", i):
            break
        out.append(c)
        i += 1
    return "".join(out)


def block_end(lines, start):
    """Index of the line that closes the brace opened on line `start`."""
    depth = 0
    for i in range(start, len(lines)):
        code = strip_code(lines[i])
        depth += code.count("{") - code.count("}")
        if depth <= 0 and i > start:
            return i
        if depth <= 0 and i == start and "{" in code:
            return i
    return None


def arms_of(lines, start, end):
    """The top-level arms of the match on lines start..end: (pattern, body lines)."""
    arms = []
    i = start + 1
    while i < end:
        raw = lines[i]
        if not raw.strip() or COMMENT_RE.match(raw):
            i += 1
            continue
        m = ARM_RE.match(strip_code(raw))
        if not m:
            return None
        pattern, rest = m.group(1), m.group(2).strip()
        if rest.endswith("{") and strip_code(raw).count("{") > strip_code(raw).count("}"):
            close = block_end(lines, i)
            if close is None or close > end:
                return None
            body = [l.strip() for l in lines[i + 1:close] if l.strip() and not COMMENT_RE.match(l)]
            arms.append((pattern, body, True))
            i = close + 1
        else:
            body = raw.split("->", 1)[1].strip()
            one = re.match(r"^\{\s*(.*?)\s*\}$", strip_code(body).strip())
            if one and one.group(1) and "{" not in one.group(1):
                # a block written on one line: `P -> { return x }`
                body = body[body.index("{") + 1:body.rindex("}")].strip()
            arms.append((pattern, [body], False))
            i += 1
    return arms


def classify(lines, idx):
    m = MATCH_RE.match(lines[idx])
    if not m or COMMENT_RE.match(lines[idx]):
        return []
    end = block_end(lines, idx)
    if end is None:
        return []
    arms = arms_of(lines, idx, end)
    if not arms:
        return []
    found = []

    # try: an Err arm that only hands the same error on.
    for pattern, body, _ in arms:
        pm = ERR_PAT_RE.match(pattern)
        if not pm:
            continue
        name = pm.group(1)
        code = [strip_code(b).strip() for b in body]
        if len(code) == 1:
            rm = ERR_RET_RE.match(code[0])
            if rm and rm.group(1) == name:
                found.append("try")
        elif len(code) == 2:
            tm = TYPED_ERR_RE.match(code[0])
            if tm and tm.group(2) == name and code[1] == "return " + tm.group(1):
                found.append("try")

    # return-match: every arm ends in `return value`, and nothing else.
    def returns_value(body):
        code = [strip_code(b).strip() for b in body]
        return len(code) == 1 and code[0].startswith("return ") and len(code[0]) > 7

    if "try" not in found and all(returns_value(b) for _, b, _ in arms):
        found.append("return-match")

    # assign-match: `var x` on the line before, every arm is `x = value`.
    prev = idx - 1
    while prev >= 0 and not lines[prev].strip():
        prev -= 1
    vm = VAR_RE.match(lines[prev]) if prev >= 0 else None
    if vm:
        name = vm.group(1)
        assign = re.compile(r"^" + re.escape(name) + r"\s*=[^=]")
        if all(len(b) == 1 and assign.match(strip_code(b[0]).strip()) for _, b, _ in arms):
            found.append("assign-match")
    return found


def scan(path):
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().split("\n")
    except (OSError, UnicodeDecodeError):
        return []
    hits = []
    for i, line in enumerate(lines):
        for kind in classify(lines, i):
            hits.append((kind, i + 1))
        code = strip_code(line)
        tm = re.search(r"(\w+)\.is_(?:ok|err)\(\)", code)
        if tm and not COMMENT_RE.match(line):
            name = tm.group(1)
            for later in lines[i:i + 8]:
                if re.search(r"\b" + re.escape(name) + r"\.expect\(", strip_code(later)):
                    hits.append(("ok-then-expect", i + 1))
                    break
    return hits


def main(argv):
    summary = "--summary" in argv
    paths = [a for a in argv[1:] if a != "--summary"]
    if not paths:
        print(__doc__)
        return 2
    files = []
    for p in paths:
        if os.path.isdir(p):
            for root, _, names in os.walk(p):
                files.extend(os.path.join(root, n) for n in names if n.endswith(".iron"))
        else:
            files.append(p)
    totals = {}
    for path in sorted(files):
        for kind, line in scan(path):
            totals.setdefault(path, {}).setdefault(kind, []).append(line)
    for path, kinds in totals.items():
        if summary:
            print(path + ": " + ", ".join("%s %d" % (k, len(v)) for k, v in sorted(kinds.items())))
        else:
            for kind, found in sorted(kinds.items()):
                for line in found:
                    print("%s:%d: %s" % (path, line, kind))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
