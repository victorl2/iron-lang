#!/usr/bin/env python3
"""A check of the files that changed, against the interfaces of the others,
reports what a check of the whole program does, after any edit (#3515,
src/analyzer/check_ifaces.h).

    check_ifaces_edits.py IRONC SRC_DIR [-j N] [--programs N] [--edits N]
                          [--seed N] [--files N]

Programs of the corpus are cut into files at random, their declarations made
`pub`, and packed as `iron` packs a package. Then one file at a time is edited
(the edits of check_reuse_edits.py). After every edit the program is checked
whole and with the kept interfaces of the states before: exit status and output
have to be the same, byte for byte. Every state is also checked with
IRON_CHECK_IFACES=verify, which checks the whole program after a slice that
found nothing. The slice was wrong if the program has something to report, or
gives a changed file another interface than the slice did.

The test fails when no program was answered from a slice.
"""
import argparse
import concurrent.futures
import os
import random
import re
import shutil
import tempfile

from check_reuse_edits import EDITS, blocks, run
from stdlib_elide_parity import corpus

OURS = re.compile(rb"^check-ifaces: (?!WRONG|DIFFERS).*\n", re.M)
WHY = re.compile(rb"^check-ifaces: (?:whole program|nothing kept): (.*)\n", re.M)
PLAIN = re.compile(r"^(?=(?:nocopy |threadsafe )*(?:func|object|interface|enum|val|var)\b)")
KEPT = "ifaces-v1.bin"


def pack(files):
    out = []
    for name, lines in files:
        text = "\n".join(lines)
        out.append('// @file: "%s" @line: 1 @lines: %d\n%s\n' % (name, text.count("\n") + 1, text))
    return "".join(out)


def cut(rng, lines, most):
    """The declarations of a program, in files of its order or any other."""
    lines = [PLAIN.sub("pub ", l) for l in lines]
    parts = blocks(lines)
    if len(parts) < 3:
        return None
    imports = [l for l in lines[:parts[0][0]] if l.startswith("import ")]
    n = rng.randint(3, max(3, min(most, len(parts))))
    files = [["%s/%s%d.iron" % (rng.choice(["src", "vendor/lib/src"]), "f", i), list(imports)]
             for i in range(n)]
    for k, (a, b) in enumerate(parts):
        at = k * n // len(parts) if rng.random() < 0.7 else rng.randrange(n)
        files[at][1] += [l for l in lines[a:b] if not l.startswith("import ")]
    return files


class Result:
    def __init__(self):
        self.problems, self.checks, self.sliced, self.broken, self.clean, self.why = [], 0, 0, 0, 0, {}
        self.last_failed = False


def one_program(ironc, texts, seed, edits, most):
    rng, res = random.Random(seed), Result()
    done, history = [], []
    with tempfile.TemporaryDirectory(prefix="iron-ifaces-") as cwd:
        prog, table = os.path.join(cwd, "all.iron"), os.path.join(cwd, "table")
        full = [ironc, "check", "--packed-source", "--borrow-check=on",
                "--borrow-check-path=vendor/=" + rng.choice(["on", "off"])]
        cmd = full + ["--borrow-cache-dir=" + table, "all.iron"]
        full += ["--no-borrow-cache", "all.iron"]

        def put(files):
            with open(prog, "w", encoding="utf-8") as f:
                f.write(pack(files))

        files = None
        for _ in range(60):     # one that has nothing to report, and keeps something
            files = cut(rng, list(rng.choice(texts)), most)
            if not files:
                continue
            put(files)
            if run(cmd, cwd) == (0, b"", b"") and os.path.exists(os.path.join(table, KEPT)):
                break
        else:
            return res
        for step in range(edits):
            if step:
                before = [(n, list(l)) for n, l in files]
                edit, i = rng.choice(EDITS), rng.randrange(len(files))
                roll = rng.random()
                if roll < 0.04 and len(files) > 3:
                    del files[i]
                    done.append("a file gone")
                elif roll < 0.08:
                    files.insert(i, ["src/new%d.iron" % step, ["pub func new%d() -> Int { return 1 }" % step]])
                    done.append("a new file")
                else:
                    edit(rng, files[i][1], texts)
                    done.append("%s in %s" % (edit.__name__, files[i][0]))
                if [list(x) for x in before] == [list(x) for x in files]:
                    continue
                history.append(before)
            put(files)
            whole = run(full, cwd, IRON_CHECK_IFACES="off")
            state = os.path.join(cwd, "state")
            shutil.rmtree(state, ignore_errors=True)
            if os.path.isdir(table):
                shutil.copytree(table, state)
            kept = run(cmd, cwd, IRON_CHECK_IFACES_TRACE="1")
            res.checks += 1
            res.last_failed = whole[0] != 0
            res.broken += whole[0] != 0
            res.sliced += b"check-ifaces: nothing to report" in kept[2]
            clean = whole == (0, b"", b"")
            res.clean += clean
            for w in WHY.findall(kept[2]) if clean else ():
                res.why[w] = res.why.get(w, 0) + 1
            kept = (kept[0], kept[1], OURS.sub(b"", kept[2]))
            what = "seed %d, after %s" % (seed, ", ".join(done) or "nothing")
            if whole != kept or whole[0] is None or whole[0] < 0:
                res.problems.append("%s\n--- whole: exit %s\n%s\n--- slice: exit %s\n%s" % (
                    what, whole[0], b"".join(whole[1:])[-1500:].decode(errors="replace"),
                    kept[0], b"".join(kept[1:])[-1500:].decode(errors="replace")))
            # The same step from the same kept state, looked at closely.
            shutil.rmtree(table, ignore_errors=True)
            if os.path.isdir(state):
                shutil.copytree(state, table)
            held = run(cmd, cwd, IRON_CHECK_IFACES="verify")
            if held != whole:
                res.problems.append("%s\n--- verify: exit %s\n%s" % (
                    what, held[0], held[2][-3000:].decode(errors="replace")))
            if res.problems:
                res.problems[0] += "\n--- the program\n" + pack(files)
                if history:
                    res.problems[0] += "\n--- before\n" + pack(history[-1])
                break
            if history and rng.random() < (0.9 if res.last_failed else 0.2):
                files = history.pop()
                done.append("undone")
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--programs", type=int, default=60)
    ap.add_argument("--edits", type=int, default=16)
    ap.add_argument("--files", type=int, default=8)
    ap.add_argument("--seed", type=int, default=3515)
    ap.add_argument("--one", action="store_true", help="only the program of --seed, whole report")
    a = ap.parse_args()
    ironc, texts = os.path.abspath(a.ironc), []
    for rel in corpus(a.src):
        with open(os.path.join(a.src, rel), encoding="utf-8", errors="replace") as f:
            text = f.read()
        if 3 <= text.count("func ") and len(text) < 60000:
            texts.append(text.split("\n"))
    total = Result()
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for r in ex.map(lambda i: one_program(ironc, texts, a.seed + i, a.edits, a.files),
                        range(1 if a.one else a.programs)):
            for p in r.problems:
                print("FAIL " + p, flush=True)
            total.problems += r.problems
            for k in ("checks", "sliced", "broken", "clean"):
                setattr(total, k, getattr(total, k) + getattr(r, k))
            for w, n in r.why.items():
                total.why[w] = total.why.get(w, 0) + n
    for w, n in sorted(total.why.items(), key=lambda x: -x[1]):
        print("  whole program, though it was right, %5d times: %s" % (n, w.decode(errors="replace")))
    if not total.sliced and not a.one:
        print("FAIL no program was answered from a slice: the test shows nothing")
        raise SystemExit(1)
    if total.problems:
        print("%d problems, %d states, %d from a slice" % (len(total.problems), total.checks, total.sliced))
        raise SystemExit(1)
    print("check_ifaces_edits OK: %d states checked, %d with nothing to report, %d of them answered "
          "from a slice" % (total.checks, total.clean, total.sliced))


if __name__ == "__main__":
    main()
