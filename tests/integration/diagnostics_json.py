#!/usr/bin/env python3
"""`--format=json` says what the text output says (#3249).

`corpus` checks fixtures of tests/compile_fail twice, as text and as JSON:
the same diagnostics, in the same order, at the same places, with the same
notes and exit status. The columns in characters are counted again from the
source, and every fix that is not one of the borrow checker (borrow_fixes.py
applies those) is applied: the error it was offered for must be gone.

`commands` is the rest of the format: `build`, `test`, `iron` in a package,
the last line of a run that fails early, standard output holding nothing but
the JSON, and one fixture for each code with a fix.

`editor` compares the fixes with the quick fixes of ironls: the same edits
in the same order.

Usage: diagnostics_json.py corpus IRONC TESTS_DIR [--part K/N]
       diagnostics_json.py commands IRONC IRON
       diagnostics_json.py editor IRONC IRONLS TESTS_DIR
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

import diag_json

HEADER = re.compile(r"^(?:error|warning|note)\[[EW]\d{4}\]: ", re.M)
# One in this many of the borrow-check fixtures: borrow_fixes.py reads the
# JSON of each.
BORROW_STEP = 12

# A program for each kind of fix that is not the borrow checker's:
# name, the code, the source, and a line of the program after the fix.
FIXES = [
    ("undefined", "E0200", 'func main() {\n    val total = 1\n    println("é {totl}")\n}\n',
     '    println("é {total}")'),
    ("literal", "E0292", 'func main() {\n    val y: Int = "4"\n    println("{y}")\n}\n',
     "    val y: Int = 4"),
    ("no_init", "E0264", 'object P {\n    var x: Int\n}\nfunc main() { println("a") }\n',
     "    init(x: Int) {"),
    ("never_reassigned", "W0613",
     'func main() {\n    var n = 1\n    println("{n}")\n}\n', "    val n = 1"),
    ("implicit_copy", "E0328",
     'object B {\n    val xs: [Int]\n}\nfunc main() {\n    val a = [1]\n    val b = B(a)\n'
     '    println("{b.xs.len()}{a.len()}")\n}\n', "    val b = B(a.copy())"),
]


def run(cmd, cwd, env=None):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600,
                       env=dict(os.environ, **(env or {})))
    return p.returncode, p.stdout.decode(errors="replace"), p.stderr.decode(errors="replace")


def place(d):
    """The `-->` line of a diagnostic, as the text output prints it."""
    span = d["span"]
    if span is None:
        return re.compile(r"  --> %s(?::0:\d+)?\n" % re.escape(d["file"] or "<unknown>"))
    return re.compile(re.escape("  --> %s:%d:%d\n" % (d["file"], span["line"], span["col"])))


def compare(report, text):
    """What is wrong with `report` as the JSON of the text output `text`."""
    starts = [m.start() for m in HEADER.finditer(text)]
    diags = report["diagnostics"]
    if len(starts) != len(diags):
        return "%d diagnostics as text, %d as JSON" % (len(starts), len(diags))
    for i, d in enumerate(diags):
        block = text[starts[i]:starts[i + 1] if i + 1 < len(starts) else len(text)]
        header = "%s[%s]: %s\n" % (d["severity"], d["code"], d["message"])
        if not block.startswith(header):
            return "diagnostic %d is %r as JSON and %r as text" % (i, header, block[:200])
        if not place(d).match(block, len(header)):
            return "%s: %s as JSON, %r as text" % (d["code"], d["span"], block[len(header):][:120])
        if d["label"] and d["label"] not in block:
            return "%s: the text has no label %r" % (d["code"], d["label"])
        for note in d["notes"]:
            if note["kind"] == "related":
                if note["span"]["file"] == d["file"] and note["message"] not in block:
                    return "%s: the text has no related label %r" % (d["code"], note["message"])
                continue
            first, *more = note["message"].split("\n")
            if "= %s: %s" % (note["kind"], first) not in block or \
                    any(line.strip() not in block for line in more):
                return "%s: the text has no %s %r" % (d["code"], note["kind"], note["message"])
        for kind in ("note", "help"):
            if "      = %s: " % kind in block and \
                    not any(n["kind"] == kind for n in d["notes"]):
                return "%s: the JSON has no %s" % (d["code"], kind)
        if d["explain"] != "iron explain " + d["code"]:
            return "%s: explain is %r" % (d["code"], d["explain"])
    s = report["summary"]
    for key, severity in (("errors", "error"), ("warnings", "warning")):
        if s[key] != sum(d["severity"] == severity for d in diags):
            return "the last line counts %d %s" % (s[key], key)
    return None


def spans(x):
    if isinstance(x, dict):
        if "line" in x and "char_col" in x:
            yield x
        for v in x.values():
            yield from spans(v)
    elif isinstance(x, list):
        for v in x:
            yield from spans(v)


def bad_columns(report, name, data):
    """A span of the file whose columns in characters are not those of its
    columns in bytes."""
    lines = data.split(b"\n") + [b""]
    for s in spans(report["diagnostics"]):
        if s["file"] != name:
            continue
        for line, col, chars in ((s["line"], s["col"], s["char_col"]),
                                 (s["end_line"], s["end_col"], s["end_char_col"])):
            if chars is None and line > len(lines):
                continue
            before = lines[line - 1][:col - 1] if line <= len(lines) else b""
            past = col - 1 - len(before)
            want = len(before.decode(errors="ignore")) + past + 1
            if b"\r" not in before and chars != want:
                return "%s: byte column %d of line %d is character %s, not %s" % (
                    name, col, line, want, chars)
    return None


def count(report, d):
    return sum((x["code"], x["message"]) == (d["code"], d["message"])
               for x in report["diagnostics"])


def fix_failures(ironc, name, data, report, env):
    """Each fix the borrow checker did not make, applied on its own."""
    tried = 0
    for d in report["diagnostics"]:
        if d.get("rule"):
            continue
        for fix in diag_json.fixes(d):
            tried += 1
            with tempfile.TemporaryDirectory() as work:
                with open(os.path.join(work, name), "wb") as f:
                    f.write(diag_json.apply(data, fix["edits"]))
                _, out, _ = run([ironc, "check", "--format=json", name], work, env)
                if count(diag_json.parse(out), d) >= count(report, d):
                    return tried, "%s: %r leaves the error" % (d["code"], fix["title"])
    return tried, None


def corpus(ironc, tests, part, parts):
    root = os.path.join(tests, "compile_fail")
    borrow = os.path.join(root, "borrow")
    files = [(root, f) for f in sorted(os.listdir(root)) if f.endswith(".iron")]
    files += [(borrow, f) for f in sorted(os.listdir(borrow)) if f.endswith(".iron")][::BORROW_STEP]
    failures, seen, tried = [], 0, 0
    for where, name in files[part::parts]:
        with open(os.path.join(where, name), "rb") as f:
            data = f.read()
        multi = b"@multi-file" in data[:600]
        env = {"IRON_MULTI_FILE_TEST": "1" if multi else "0"}
        code, _, text = run([ironc, "check", name], where, env)
        jcode, out, _ = run([ironc, "check", "--format=json", name], where, env)
        try:
            report = diag_json.parse(out)
        except ValueError as e:
            failures.append("%s: %s" % (name, e))
            continue
        why = compare(report, text) or (None if multi else bad_columns(report, name, data))
        if code != jcode or report["summary"]["success"] != (code == 0):
            why = "exit %d as text, %d as JSON, success %s" % (code, jcode,
                                                               report["summary"]["success"])
        if not why and not multi:
            n, why = fix_failures(ironc, name, data, report, env)
            tried += n
        if why:
            failures.append("%s: %s" % (name, why))
        seen += len(report["diagnostics"])
    print("%d fixtures, %d diagnostics, %d fixes applied" % (len(files[part::parts]), seen, tried))
    if seen == 0:
        failures.append("no diagnostic at all")
    return failures


def commands(ironc, iron):
    failures = []

    def expect(what, ok, detail=""):
        if not ok:
            failures.append("%s %s" % (what, detail))

    def report(cmd, cwd):
        code, out, err = run(cmd, cwd)
        try:
            r = diag_json.parse(out)
        except ValueError as e:
            failures.append("%s: %s\n%s" % (" ".join(cmd[1:]), e, err[-600:]))
            return code, {"diagnostics": [], "summary": {}}, err
        expect(" ".join(cmd[1:]), r["summary"]["success"] == (code == 0), "success and the status")
        expect(" ".join(cmd[1:]), all(x["schema_version"] == 1 for x in
                                      r["diagnostics"] + [r["summary"]]), "schema_version")
        return code, r, err

    def codes(r):
        return [d["code"] for d in r["diagnostics"]]

    with tempfile.TemporaryDirectory() as work:
        def write(path, text):
            path = os.path.join(work, path)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(text.encode())

        for name, code, text, line in FIXES:
            write(name + ".iron", text)
            _, r, _ = report([ironc, "check", "--format=json", name + ".iron"], work)
            fix = next((d["fix"] for d in r["diagnostics"] if d["code"] == code), None)
            expect(name, fix, "no fix for %s in %s" % (code, codes(r)))
            if fix:
                after = diag_json.apply(text.encode(), fix["edits"]).decode()
                expect(name, line in after.split("\n"), "the fix gives\n" + after)
            why = bad_columns(r, name + ".iron", text.encode())
            expect(name, not why, why)

        # A program with a warning: build, and what each command leaves on
        # standard output.
        write("warn.iron", 'func main() {\n    var n = 1\n    println("{n}")\n}\n')
        for flags in ([], ["--verbose"], ["--emit-c"], ["--release"]):
            code, r, _ = report([ironc, "build", "--format=json", *flags, "warn.iron"], work)
            expect("build %s" % flags, code == 0 and codes(r) == ["W0613"], codes(r))
        code, r, err = report([ironc, "build", "--format=json", "--warnings-as-errors", "warn.iron"],
                              work)
        expect("build --warnings-as-errors", code == 1 and codes(r) == ["W0613"], codes(r))
        _, _, text = run([ironc, "build", "undefined.iron"], work)
        _, r, _ = report([ironc, "build", "--format=json", "undefined.iron"], work)
        expect("build undefined.iron", not compare(r, text), compare(r, text))

        # Early failures still end with the last line.
        for cmd in (["build", "none.iron"], ["check", "none.iron"], ["build", "--nope", "warn.iron"],
                    ["check"], ["test", "none.iron"]):
            code, r, err = report([ironc, cmd[0], "--format=json", *cmd[1:]], work)
            expect(" ".join(cmd), code != 0 and not r["diagnostics"] and err, "status %d" % code)
        code, out, err = run([ironc, "run", "--format=json", "warn.iron"], work)
        expect("run --format=json", code == 1 and not out and "check, build and test" in err, err)
        code, out, _ = run([ironc, "check", "--format=json", "--format=text", "warn.iron"], work)
        expect("--format=text wins", code == 0 and not out, out)
        code, out, _ = run([ironc, "check", "--format=json", "--why=warn.iron:2", "warn.iron"], work)
        expect("--why keeps its own document", '"loans"' in out and "summary" not in out, out)

        # Tests: their output is not on standard output.
        write("t.iron", 'test "good" {\n    println("printed")\n    assert(1 == 1)\n}\n'
                        'test "bad" { assert(1 == 2) }\n')
        code, r, err = report([ironc, "test", "--format=json", "t.iron"], work)
        expect("test", code == 1 and r["summary"].get("tests") ==
               {"passed": 1, "failed": 1, "filtered_out": 0}, r["summary"])
        code, r, err = report([ironc, "test", "--format=json", "t.iron", "good"], work)
        expect("test good", code == 0 and r["summary"].get("tests") ==
               {"passed": 1, "failed": 0, "filtered_out": 1}, r["summary"])

        # A package: paths of its files, and one last line.
        write("pkg/iron.toml", '[package]\nname = "pkg"\nversion = "0.1.0"\n')
        write("pkg/src/main.iron", 'func main() {\n    println("{two()}")\n}\n')
        write("pkg/src/two.iron", '-- é\npub func two() -> Int {\n    var n = 2\n    return n\n}\n')
        write("pkg/tests/unit.iron", 'test "two" { assert(two() == 2) }\n')
        write("pkg/tests/test_alone.iron", 'func main() { println("alone") }\n')
        pkg = os.path.join(work, "pkg")
        for cmd in ("check", "build", "test"):
            code, r, err = report([iron, cmd, "--format=json"], pkg)
            expect("iron " + cmd, code == 0 and "src/two.iron" in
                   [d["file"] for d in r["diagnostics"]], "%d %s" % (code, codes(r)))
            tests = {"passed": 2, "failed": 0, "filtered_out": 0} if cmd == "test" else None
            expect("iron " + cmd, r["summary"].get("tests", 0) == tests, r["summary"])
        write("pkg/src/two.iron", "pub func two() -> Int {\n    return tw\n}\n")
        for cmd in ("check", "build", "test"):
            _, _, text = run([iron, cmd], pkg)
            code, r, err = report([iron, cmd, "--format=json"], pkg)
            expect("iron " + cmd, code == 1 and "E0200" in codes(r), codes(r))
            expect("iron " + cmd, not compare(r, text), compare(r, text))
        os.remove(os.path.join(pkg, "iron.toml"))
        for cmd in ("check", "build", "test"):
            code, r, err = report([iron, cmd, "--format=json"], pkg)
            expect("iron %s without iron.toml" % cmd, code == 1 and "iron.toml" in err, err)
        # A .iron file goes to ironc as it is.
        code, r, _ = report([iron, "check", "--format=json", "warn.iron"], work)
        expect("iron check FILE", code == 0 and codes(r) == ["W0613"], codes(r))
    return failures


def editor(ironc, ironls, tests):
    from borrow_why_time import Server
    failures, compared = [], 0
    borrow = os.path.join(tests, "compile_fail", "borrow")
    texts = [(name + ".iron", text) for name, _, text, _ in FIXES]
    for name in ("loan_arena_restore.iron", "for_append_call.iron"):
        path = os.path.join(borrow, name)
        if not os.path.exists(path):
            path = os.path.join(tests, "integration", "borrow_fixes", name)
        if os.path.exists(path):
            with open(path, encoding="utf-8") as f:
                texts.append((name, f.read()))
    with tempfile.TemporaryDirectory() as work:
        server = Server(ironls, work)
        try:
            server.send("initialize", {"processId": os.getpid(), "rootUri": "file://" + work,
                                       "capabilities": {}})
            server.send("initialized", {}, notify=True)
            for name, text in texts:
                path = os.path.join(work, name)
                with open(path, "wb") as f:
                    f.write(text.encode())
                _, out, _ = run([ironc, "check", "--format=json", name], work)
                uri = "file://" + path
                server.send("textDocument/didOpen", {"textDocument": {
                    "uri": uri, "languageId": "iron", "version": 1, "text": text}}, notify=True)
                lines = text.split("\n")

                def utf16(line, col):
                    before = lines[line - 1].encode()[:col - 1].decode()
                    return {"line": line - 1, "character": len(before.encode("utf-16-le")) // 2}

                for d in diag_json.parse(out)["diagnostics"]:
                    fixes = diag_json.fixes(d)
                    if not fixes:
                        continue
                    at = {"start": utf16(d["span"]["line"], d["span"]["col"]),
                          "end": utf16(d["span"]["end_line"], d["span"]["end_col"])}
                    actions = server.send("textDocument/codeAction", {
                        "textDocument": {"uri": uri}, "range": at,
                        "context": {"diagnostics": [], "only": ["quickfix"]}}) or []
                    # Another diagnostic may be at the same place.
                    actions = [a for a in actions if any(
                        x.get("code") in (d["code"], "E" + d["code"][1:])
                        for x in a.get("diagnostics", []))]
                    got = []
                    for a in actions:
                        edit = server.send("codeAction/resolve", a).get("edit") or {}
                        changes = [e for es in edit.get("changes", {}).values() for e in es]
                        for dc in edit.get("documentChanges", []):
                            changes += dc["edits"]
                        got.append([(e["range"]["start"], e["range"]["end"], e["newText"])
                                    for e in changes])
                    want = [[(utf16(e["line"], e["col"]), utf16(e["end_line"], e["end_col"]),
                              e["new_text"]) for e in f["edits"]] for f in fixes]
                    compared += len(want)
                    if got != want:
                        failures.append("%s: %s: the editor offers %s, the JSON %s" %
                                        (name, d["code"], got, want))
        finally:
            server.close()
    print("%d fixes compared" % compared)
    if compared < len(FIXES) + 1:
        failures.append("too few fixes compared")
    return failures


def main():
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument("what", choices=("corpus", "commands", "editor"))
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--part", default="0/1")
    args = ap.parse_args()
    paths = [os.path.abspath(p) for p in args.paths]
    if args.what == "corpus":
        failures = corpus(*paths, *(int(x) for x in args.part.split("/")))
    else:
        failures = {"commands": commands, "editor": editor}[args.what](*paths)
    for f in failures:
        print("FAIL: " + f)
    print("diagnostics_json %s" % ("FAILED (%d)" % len(failures) if failures else "OK"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
