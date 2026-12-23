#!/usr/bin/env python3
"""check_abi_gate.py -- every bridge call of the ml shim that reports a
status is made through the ABI gate (issue #1925).

    check_abi_gate.py SRC_DIR

The shim (src/stdlib/iron_ml.c and the generated iron_ml_ops_glue.h) must
not ask anything of a bridge of another ABI version or operator table. A
bridge entry that reports a status takes `&message`; each such call must
be the argument of ABI_GATED(...), which returns the refusal instead of
calling. The entries the gate itself uses, and those with no status that
the shim's comment lists as not gated, take no message and are not looked
at here; tests/integration/ml/faults runs a program against a bridge of
another ABI for those.
"""
import os
import re
import sys


def calls(text):
    """(name, start, end) of every iron_ml_*(...) call, end past the ')'."""
    out = []
    for m in re.finditer(r"\biron_ml_\w+\(", text):
        depth, i = 1, m.end()
        while depth and i < len(text):
            c = text[i]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
            i += 1
        out.append((m.group(0)[:-1], m.start(), i))
    return out


def strip_comments(text):
    return re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)


def check(path):
    text = strip_comments(open(path, encoding="utf-8").read())
    bad, gated = [], 0
    for name, start, end in calls(text):
        if "&message" not in text[start:end]:
            continue
        before = text[:start].rstrip()
        after = text[end:].lstrip()
        if before.endswith("ABI_GATED(") and after.startswith(")"):
            gated += 1
        else:
            bad.append("%s:%d: %s reports a status and is not called through ABI_GATED"
                       % (path, text.count("\n", 0, start) + 1, name))
    return gated, bad


def main():
    src = sys.argv[1]
    total, bad = 0, []
    for rel, least in (("src/stdlib/iron_ml.c", 80), ("src/stdlib/iron_ml_ops_glue.h", 2000)):
        gated, b = check(os.path.join(src, rel))
        if gated < least:
            b.append("%s: %d gated calls found, at least %d expected (did the shim's form change?)"
                     % (rel, gated, least))
        total += gated
        bad += b
    for line in bad:
        print(line)
    if bad:
        return 1
    print("ok: %d bridge calls go through the ABI gate" % total)
    return 0


if __name__ == "__main__":
    sys.exit(main())
