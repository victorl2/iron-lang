#!/usr/bin/env python3
"""Every part of the key of a kept function is needed (#3515,
src/analyzer/check_reuse.h).

    check_reuse_parts.py MUTANT SRC_DIR [-j N] [-v]

MUTANT is `ironc_reuse_mutant`, a compiler that makes its keys without the
part that IRON_CHECK_REUSE_LEAVE_OUT names. With the whole key each edit below
is reported as a full check reports it. Then the parts are taken away one at a
time, and at least one edit has to come out wrong: what a full check reports
is missing, or a function that had to be looked at again was left out. A part
that can be lost without this test noticing is a failure, and so is one that
the source has and this test does not know. ARGUED names those that no edit
can need, with the reason.

The edits are the pairs of check_reuse_probes.py, and for what is the same for
all functions of a check (the command, the files it names, the environment, the
library, the compiler) a change of just that, after which no function may be
left out; for the files also one that hides an error.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import tempfile

from check_reuse_probes import NAMES, MAIN, PROBES, VIEW, numbered

ARGUED = {
    "order": "two declarations of one name are an error (E0201), and a program with an error adds "
             "nothing to the table",
    "template": "nothing can be added to a generic type (E0101: no generic patch), and the text of "
                "an instance is that of the template",
    "elided": "the body that was set aside is one of the library, where these passes report nothing",
    "instances": "an attempt to report counts even when the report is dropped as a repeat, so an "
                 "instance that repeats another's report is not kept anyway",
    "errors": "a function is kept for what its key covers, and what an error elsewhere kept from "
              "it is in there too; not adding anything then is caution",
}
AGAIN = re.compile(r"^check-reuse: again (\S+)( \(task\))?$", re.M)
OURS = re.compile(r"^check-reuse: .*\n", re.M)

FILES = """\
// @file: "shapes.iron" @line: 1 @lines: 8
pub object P { pub val hp: Int }
pub object Slot {
    var p: ?*P
    pub init() { self.p = null }
    pub func set(x: *P) { println("{x.hp}") }
    pub func hp() -> Int { return 0 }
}

// @file: "main.iron" @line: 1
func main() {
    var slot = Slot()
    {
        val inner = P(8)
        slot.set(inner)
    }
    println("{slot.hp()}")
}
"""


class Place:
    """A directory with a table of its own, and the compiler that uses it."""

    def __init__(self, a, top, part):
        self.a, self.cwd, self.exe = a, os.path.join(top, "work"), a.mutant
        self.table = os.path.join(top, "table")
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("IRON_CHECK_REUSE")}
        self.env.update(IRON_BORROW_CACHE_MIN_FUNCS="0")
        if part:
            self.env["IRON_CHECK_REUSE_LEAVE_OUT"] = part
        os.mkdir(self.cwd)

    def put(self, text, name="prog.iron"):
        with open(os.path.join(self.cwd, name), "w", encoding="utf-8") as f:
            f.write(text)

    def run(self, flags, **env):
        table = ["--no-borrow-cache"] if env.get("IRON_CHECK_REUSE") else \
                ["--borrow-cache-dir=" + self.table]
        p = subprocess.run([self.exe, "check"] + flags + table + ["prog.iron"], cwd=self.cwd,
                           env=dict(self.env, **env), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True, errors="replace", timeout=600)
        return p.returncode, p.stdout, p.stderr

    def fill(self, flags):
        code, _, err = self.run(flags)
        if code or not os.path.exists(os.path.join(self.table, "check-v1.bin")):
            raise SystemExit("FAIL the first program is refused, or no table is written:\n" + err)

    def wrong(self, flags, again=""):
        """What comes out other than it has to, or "". The two runs are apart
        in what is reported, or `again` was not looked at."""
        kept = self.run(flags, IRON_CHECK_REUSE_TRACE="names")
        if again and again not in [m[1] for m in AGAIN.finditer(kept[2])]:
            return "`%s` was left out" % again
        full = self.run(flags, IRON_CHECK_REUSE="off")
        kept = (kept[0], kept[1], OURS.sub("", kept[2]))
        return "" if kept == full else "a full check: exit %d\n%s\nwith the table: exit %d\n%s" % (
            full[0], full[2], kept[0], kept[2])


def edit_of(p):
    def test(place):
        place.put(numbered(p.first, 1))
        place.fill(p.before)
        place.put(numbered(p.then, 1))
        said = "" if p.again else place.run(p.after, IRON_CHECK_REUSE="off")[2]
        if not p.again and not said:
            return "the edit makes nothing report anything"
        return place.wrong(p.after, numbered(p.again, 1))
    return test


PLAIN = numbered(NAMES + VIEW % "val n = 1" + MAIN % "under@()", 1)
ON = ["--borrow-check=on"]


def flag(place):
    place.put(PLAIN)
    place.fill(ON)
    return place.wrong(ON + ["--warnings-as-errors"], "under1")


def contract(place):
    """The contract of `Slot.set` says that it keeps its argument: an error
    in `main`, whose text and whose callees are as they were."""
    flags = ON + ["--packed-source", "--borrow-contract=iron.borrow", "--borrow-contract-files"]
    place.put(FILES)
    place.run(flags + ["--update-contracts"])
    place.fill(flags)
    path = os.path.join(place.cwd, "iron.borrow")
    with open(path, encoding="utf-8") as f:
        text = f.read()
    wide = re.sub(r"^(Slot\.set.* full)$", r"\1: x>self", text, flags=re.M)
    if wide == text:
        raise SystemExit("FAIL no contract of Slot.set:\n" + text)
    place.put(wide, "iron.borrow")
    if "E0376" not in place.run(flags, IRON_CHECK_REUSE="off")[2]:
        return "the contract makes nothing report anything"
    return place.wrong(flags)


def manifest(place):
    place.put(PLAIN)
    place.put('[package]\nname = "app"\n', "iron.toml")
    place.fill(ON + ["--package-root", "."])
    place.put('[package]\nname = "app"\nborrow_check = "on"\n', "iron.toml")
    return place.wrong(ON + ["--package-root", "."], "under1")


def environment(place):
    place.put(PLAIN)
    place.fill(ON)
    place.env["IRON_SOMETHING"] = "1"
    return place.wrong(ON, "under1")


def directory(place):
    place.put(PLAIN)
    place.fill(ON)
    old, place.cwd = place.cwd, place.cwd + "2"
    shutil.copytree(old, place.cwd)
    return place.wrong(ON, "under1")


def compiler(place):
    place.put(PLAIN)
    place.fill(ON)
    copy = os.path.join(place.cwd, "ironc")
    # Written by another process: a program started here meanwhile would hold
    # the file open for writing, and it could not be run ("Text file busy").
    subprocess.run(["cp", place.exe, copy], check=True)
    place.exe = copy
    return place.wrong(ON, "under1")


def library(place):
    lib = os.path.join(place.cwd, "lib")
    shutil.copytree(os.path.join(place.a.src, "src", "stdlib"), os.path.join(lib, "stdlib"))
    place.env["IRON_LIB_DIR"] = lib
    place.put(PLAIN)
    place.fill(ON)
    with open(os.path.join(lib, "stdlib", "hashable.iron"), "a", encoding="utf-8") as f:
        f.write("// a comment\n")
    return place.wrong(ON, "under1")


EDITS = [(p.name, edit_of(p)) for p in PROBES] + [
    ("another flag", flag), ("a contract says more", contract), ("iron.toml", manifest),
    ("a variable of the environment", environment), ("another directory", directory),
    ("another compiler", compiler), ("another library", library)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mutant")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    a.mutant, a.src = os.path.abspath(a.mutant), os.path.abspath(a.src)
    with open(os.path.join(a.src, "src", "analyzer", "check_reuse.c"), encoding="utf-8") as f:
        parts = sorted(set(re.findall(r'IN_KEY\("([^"]+)"\)', f.read())))
    problems = ["ARGUED has `%s`, which is no part" % p for p in ARGUED if p not in parts]

    def one(part, edit):
        with tempfile.TemporaryDirectory(prefix="iron-parts-") as top:
            return edit(Place(a, top, part))

    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        whole = [(name, ex.submit(one, "", edit)) for name, edit in EDITS]
        problems += ["whole key, %s: %s" % (n, w.result()) for n, w in whole if w.result()]
        if not problems:
            lost = {p: [(n, ex.submit(one, p, e)) for n, e in EDITS] for p in parts}
            for part, runs in lost.items():
                by = [n for n, r in runs if r.result()]
                if a.v or bool(by) == (part in ARGUED):
                    print("%s: noticed by %s" % (part, ", ".join(by) or "nothing"), flush=True)
                if not by and part not in ARGUED:
                    problems.append("the key without `%s`: no edit notices" % part)
                if by and part in ARGUED:
                    problems.append("`%s` is needed after all: take it out of ARGUED" % part)
    for p in problems:
        print("FAIL " + p)
    if problems:
        raise SystemExit(1)
    print("check_reuse_parts OK: %d parts, %d edits, %d parts argued" %
          (len(parts), len(EDITS), len(ARGUED)))


if __name__ == "__main__":
    main()
