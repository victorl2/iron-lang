#!/usr/bin/env python3
"""What one edit costs the language server (#1284, #1288).

    edit_budget.py IRONLS FILE=MAX_MILLIONS [FILE=MAX_MILLIONS ...]

For each FILE, ironls runs under callgrind twice: the document opened and
edited once, then opened and edited four times, each edit waiting for its
diagnostics. The difference over three is the instructions of one edit
(start-up, the first analysis and shutdown cancel out); it must stay
within MAX_MILLIONS. An edit analyzes the document with the standard
library bodies it cannot reach left out and the ml operators it does not
name pruned, as `ironc check` does: before, an `import ml` document paid
for all 31,000 generated lines on every keystroke (2,839 million
instructions, Debug).

Exits 77 (skipped) without valgrind.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from package_files import Client  # noqa: E402

WAIT = 1200.0


def session(ironls, text, edits):
    with tempfile.TemporaryDirectory(prefix="iron-lsp-budget-") as tmp:
        root = os.path.realpath(tmp)
        with open(os.path.join(root, "prog.iron"), "w") as f:
            f.write(text)
        c = Client(ironls, root)
        try:
            root_uri = Path(root).as_uri()
            c.request("initialize", {"processId": os.getpid(), "rootUri": root_uri,
                                     "capabilities": {},
                                     "workspaceFolders": [{"uri": root_uri, "name": "p"}]},
                      wait=WAIT)
            c.notify("initialized", {})
            c.open("prog.iron")
            c.diagnostics("prog.iron")
            uri = c.uri("prog.iron")
            for i in range(edits):
                c.diags.pop(uri, None)
                c.notify("textDocument/didChange", {
                    "textDocument": {"uri": uri, "version": i + 2},
                    "contentChanges": [{"text": text + "\n// edit %d\n" % i}]})
                if not c.pump(lambda: uri in c.diags, wait=WAIT):
                    raise AssertionError("no diagnostics after edit %d" % i)
            c.request("shutdown", None, wait=WAIT)
            c.notify("exit", None)
            c.proc.wait(timeout=WAIT)
        finally:
            if c.proc.poll() is None:
                c.proc.kill()


def instructions(ironls, text, edits, work):
    log = os.path.join(work, "vg.log")
    if os.path.exists(log):
        os.remove(log)
    wrapper = os.path.join(work, "ironls")
    with open(wrapper, "w") as f:
        f.write("#!/bin/sh\nexec valgrind --tool=callgrind --callgrind-out-file=%s/cg.out "
                "%s 2>>%s\n" % (work, ironls, log))
    os.chmod(wrapper, 0o755)
    session(wrapper, text, edits)
    with open(log) as f:
        m = re.search(r"I\s+refs:\s+([\d,]+)", f.read())
    if not m:
        raise AssertionError("no instruction count")
    return int(m.group(1).replace(",", ""))


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    if not shutil.which("valgrind"):
        print("edit_budget SKIP: no valgrind")
        return 77
    ironls = os.path.abspath(sys.argv[1])
    fails = 0
    with tempfile.TemporaryDirectory(prefix="iron-lsp-budget-vg-") as work:
        for arg in sys.argv[2:]:
            path, _, budget = arg.rpartition("=")
            with open(path) as f:
                text = f.read()
            one = instructions(ironls, text, 1, work)
            four = instructions(ironls, text, 4, work)
            per_edit = (four - one) // 3 // 1000000
            ok = per_edit <= int(budget)
            print("%s %s: %d million instructions per edit (budget %s)" %
                  ("ok  " if ok else "FAIL", os.path.basename(path), per_edit, budget))
            fails += not ok
    if fails:
        print("edit_budget FAIL: %d" % fails)
        return 1
    print("edit_budget OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
