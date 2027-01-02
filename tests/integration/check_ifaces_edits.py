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

The pairs of check_reuse_probes.py, where an edit makes a function report
something that does not name what was edited, are cut into files too, each in
several ways.

So are programs where the facts about handles (borrow_handles.h) are inferred
for what one file has, and the edit is in another (HANDED, #4272).

The test fails when no program was answered from a slice.

A file added to the corpus leaves the programs of a seed as they are, unless it
is drawn itself (Corpus), so that a failure is seldom met first by a change that
only adds a fixture (#4272).
"""
import argparse
import concurrent.futures
import hashlib
import os
import random
import re
import shutil
import tempfile

from check_reuse_edits import EDITS, FLAGS, Corpus, Draws, blocks
from check_reuse_edits import run as run_it
from check_reuse_probes import PROBES, numbered
from stdlib_elide_parity import corpus

OURS = re.compile(rb"^check-ifaces: (?!WRONG|DIFFERS).*\n", re.M)
WHY = re.compile(rb"^check-ifaces: (?:whole program|nothing kept): (.*)\n", re.M)
PLAIN = re.compile(r"^(?=(?:nocopy |threadsafe )*(?:func|object|interface|enum|val|var)\b)")
KEPT = "ifaces-v1.bin"
ON = ["--borrow-check=on", "--borrow-check-path=vendor/=on"]
MODES = [ON, ["--borrow-check=on", "--borrow-check-path=vendor/=off"]] + FLAGS
LEAVE_OUT = []


def run(cmd, cwd, **extra):
    if LEAVE_OUT:
        extra["IRON_CHECK_IFACES_LEAVE_OUT"] = LEAVE_OUT[0]
    return run_it(cmd, cwd, **extra)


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
    for name, text in files:
        if rng.random() < 0.3:
            text.insert(0, "import " + rng.choice(files)[0].split("/")[-1][:-5])
    return files


class Corpus:
    """The programs of the repository, by path. A draw takes the path with the
    highest hash beside a number of the generator: with one file more, one draw
    in as many as there are files takes another program, and the generator goes
    on as it did. An index into the list moved every draw with every new file."""

    def __init__(self, texts):
        self.texts = texts

    def draw(self, salt):
        salt = salt.to_bytes(8, "little")
        return self.texts[max(self.texts, key=lambda path: hashlib.blake2b(
            path.encode(), digest_size=8, key=salt).digest())]


class Draws(random.Random):
    def choice(self, seq):
        return seq.draw(self.getrandbits(64)) if isinstance(seq, Corpus) else super().choice(seq)


class Result:
    def __init__(self):
        self.problems, self.checks, self.sliced, self.broken, self.clean, self.why = [], 0, 0, 0, 0, {}
        self.told = 0
        self.last_failed = False


class Kept:
    """A directory with a program and the interfaces kept of its states."""

    def __init__(self, ironc, cwd, flags):
        self.cwd, self.prog = cwd, os.path.join(cwd, "all.iron")
        self.table, self.state = os.path.join(cwd, "table"), os.path.join(cwd, "state")
        self.ironc = ironc
        self.ask(flags)

    def ask(self, flags):
        """The flags of the next checks: the interfaces kept under others do not count."""
        self.full = [self.ironc, "check", "--packed-source", *flags]
        self.cmd = self.full + ["--borrow-cache-dir=" + self.table, "all.iron"]
        self.full += ["--no-borrow-cache", "all.iron"]

    def put(self, files):
        with open(self.prog, "w", encoding="utf-8") as f:
            f.write(pack(files))

    def start(self, files):
        """Has it nothing to report, and are its interfaces kept?"""
        self.put(files)
        return run(self.cmd, self.cwd) == (0, b"", b"") and \
            os.path.exists(os.path.join(self.table, KEPT))

    def compare(self, res, what, files, before):
        """The next state, whole and from the kept interfaces."""
        self.put(files)
        whole = run(self.full, self.cwd, IRON_CHECK_IFACES="off")
        shutil.rmtree(self.state, ignore_errors=True)
        if os.path.isdir(self.table):
            shutil.copytree(self.table, self.state)
        kept = run(self.cmd, self.cwd, IRON_CHECK_IFACES_TRACE="1")
        clean = whole == (0, b"", b"")
        res.checks += 1
        res.last_failed = whole[0] != 0
        res.broken += whole[0] != 0
        res.clean += clean
        res.sliced += b"check-ifaces: nothing to report" in kept[2]
        res.told += b"check-ifaces: errors to report" in kept[2]
        for w in WHY.findall(kept[2]) if clean else ():
            res.why[w] = res.why.get(w, 0) + 1
        kept = (kept[0], kept[1], OURS.sub(b"", kept[2]))
        problems = []
        if whole != kept or whole[0] is None or whole[0] < 0:
            problems.append("%s\n--- whole: exit %s\n%s\n--- slice: exit %s\n%s" % (
                what, whole[0], b"".join(whole[1:])[-1500:].decode(errors="replace"),
                kept[0], b"".join(kept[1:])[-1500:].decode(errors="replace")))
        # The same step from the same kept state, looked at closely.
        shutil.rmtree(self.table, ignore_errors=True)
        if os.path.isdir(self.state):
            shutil.copytree(self.state, self.table)
        held = run(self.cmd, self.cwd, IRON_CHECK_IFACES="verify")
        if held != whole:
            problems.append("%s\n--- verify: exit %s\n%s" % (
                what, held[0], held[2][-3000:].decode(errors="replace")))
        if problems:
            problems[0] += "\n--- the program\n" + pack(files) + "\n--- before\n" + pack(before)
        res.problems += problems
        return not problems


def one_program(ironc, texts, seed, edits, most):
    rng, res = Draws(seed), Result()
    done, history = [], []
    with tempfile.TemporaryDirectory(prefix="iron-ifaces-") as cwd:
        flags = rng.choice(MODES)
        k, files = Kept(ironc, cwd, flags), None
        for _ in range(60):
            files = cut(rng, list(rng.choice(texts)), most)
            if files and k.start(files):
                break
        else:
            return res
        last = files
        for step in range(edits):
            before = [(n, list(l)) for n, l in files]
            edit, i, roll = rng.choice(EDITS), rng.randrange(len(files)), rng.random()
            if rng.random() < 0.05:
                flags = rng.choice(MODES)
                k.ask(flags)
                done.append("flags %s" % " ".join(flags))
            elif roll < 0.04 and len(files) > 3:
                del files[i]
                done.append("a file gone")
            elif roll < 0.08:
                files.insert(i, ["src/new%d.iron" % step,
                                 ["pub func new%d() -> Int { return 1 }" % step]])
                done.append("a new file")
            else:
                edit(rng, files[i][1], texts)
                done.append("%s in %s" % (edit.__name__, files[i][0]))
            if [list(x) for x in before] == [list(x) for x in files] and not done[-1].startswith("flags"):
                continue
            history.append(before)
            if not k.compare(res, "seed %d, %s, after %s" % (
                    seed, " ".join(flags), ", ".join(done)), files, last):
                break
            last = [(n, list(l)) for n, l in files]
            if history and rng.random() < (0.9 if res.last_failed else 0.2):
                files = [[n, l] for n, l in history.pop()]
                done.append("undone")
    return res


def one_probe(ironc, probe, seed):
    """An edit that makes a function report something it does not touch, with
    the function, what it calls and what is edited in any files."""
    rng, res = random.Random(seed), Result()

    def public(text):
        return "\n".join(PLAIN.sub("pub ", l) for l in text.split("\n"))

    files = cut(rng, numbered(probe.first, 1).split("\n"), 8)
    if not files:
        return res
    before = [(n, list(l)) for n, l in files]
    old, new = public(numbered(probe.old, 1)), public(numbered(probe.new, 1))
    if old:
        for f in files:
            text = "\n".join(f[1])
            if old in text:
                f[1] = text.replace(old, new).split("\n")
                break
        else:
            return res
    elif rng.random() < 0.3:
        files.insert(rng.randrange(len(files) + 1), ["src/added.iron", new.split("\n")])
    else:
        rng.choice(files)[1].extend(new.split("\n"))
    with tempfile.TemporaryDirectory(prefix="iron-ifaces-") as cwd:
        k = Kept(ironc, cwd, MODES[0])
        if k.start(before):
            what = "probe %r, seed %d" % (probe.name, seed)
            # There, back, and there again from what the way back has kept.
            if k.compare(res, what, files, before) and k.compare(res, what + ", back", before, files):
                k.compare(res, what + ", again", files, before)
    return res


# What a function does with a handle it is given, in the file that is edited: in
# a field of `self`, in the result, in the result of another file's function.
GIVEN = ["shared [String]", "(Int, shared [String])", "(Int, (Int, shared [String]))", "shared [String]?",
         "(Int, shared [String])?", "shared P", "(Int, weak P)", "(Int, func() -> Int)", "(Int, Int)"]
KEEPS = '''\
pub object K {
    var f: %s
    pub init(f: %s) { self.f = f }
}
'''
GIVES = "pub func gives(x: %s) -> %s { return x }\n"
PASSES = "pub func passes(x: %s) -> %s { return same(x) }\n"
SAME = "pub func same(x: %s) -> %s { return x }\n"
P = "pub object P {\n    pub val n: Int\n}\n"
MAIN = "func main() { println(\"\") }\n"
GLOBAL = "pub var table: shared [String] = shared [\"a\"]\n"
BLOCK = "pub object Loud {\n    pub val n: Int\n    drop { println(\"\") }\n}\n"
BOX = "pub object Held[T] {\n    pub val v: T\n    drop { println(\"\") }\n}\n"
PAD = "".join("pub func pad%d(x: Int) -> Int { return x + %d }\n" % (i, i) for i in range(30))
# name, the other files, the edited file before and after the edit, and can a slice answer?
# `@` is the function that is given a handle.
HANDED = [
    ("main in another file", [MAIN], "", "@", True),
    ("no main", [""], "", "@", True),
    ("main and a global in others", [MAIN, GLOBAL], "", "@", True),
    ("main edited, a global in another", [GLOBAL], MAIN, MAIN + "@", True),
    ("main edited, a block in another", [BLOCK], MAIN, MAIN + "@", True),
    ("main edited, a generic with a block in another", [BOX], MAIN, MAIN + "@", True),
    ("the first value of a generic with a block", [MAIN, BOX], "",
     "@pub func makes() -> Int {\n    val b = Held(1)\n    return b.v\n}\n", True),
    ("the first global", [MAIN], "@", "@" + GLOBAL, False),
    ("the last global goes", [MAIN], "@" + GLOBAL, "@", False),
    ("main goes", [""], "@" + MAIN, "@", False),
    ("main comes", [""], "@", "@" + MAIN, False),
]


def one_handed(ironc, case, given, does):
    """There and back; a check of a slice and one of the program have to say
    the same of the function (`verify`)."""
    name, others, old, new, can = case
    what, res = does.replace("%s", given), Result()
    if does is PASSES:
        others = others + [SAME % (given, given)]

    def files(text):
        texts = [text.replace("@", what)] + others + [P, PAD]
        return [["src/f%d.iron" % i, t.split("\n")] for i, t in enumerate(texts)]

    before, after = files(old), files(new)
    with tempfile.TemporaryDirectory(prefix="iron-ifaces-") as cwd:
        k = Kept(ironc, cwd, MODES[0])
        label = "%s, given %s, %s" % (name, given, what.split("(")[0])
        if not k.start(before):
            res.problems.append(label + ": nothing is kept of the program before the edit")
        elif k.compare(res, label, after, before) and (res.sliced > 0) != can:
            res.problems.append("%s: answered %s, which is not expected" % (
                label, "from a slice" if res.sliced else "by a check of the whole program"))
        elif not res.problems:
            k.compare(res, label + ", back", before, after)
        if res.broken:
            res.problems.append(label + ": the program has errors")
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
    ap.add_argument("--cuts", type=int, default=6, help="ways to cut each probe into files")
    ap.add_argument("--one", action="store_true", help="only the program of --seed, whole report")
    ap.add_argument("--leave-out", help="with ironc_reuse_mutant: what the slices do without; the "
                    "test should fail (check_ifaces_parts.py)")
    a = ap.parse_args()
    LEAVE_OUT.extend([a.leave_out] if a.leave_out else [])
    ironc, texts = os.path.abspath(a.ironc), {}
    for rel in corpus(a.src):
        with open(os.path.join(a.src, rel), encoding="utf-8", errors="replace") as f:
            text = f.read()
        if 3 <= text.count("func ") and len(text) < 60000:
            texts[rel] = text.split("\n")
    texts = Corpus(texts)
    total = Result()
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        work = [ex.submit(one_program, ironc, texts, a.seed + i, a.edits, a.files)
                for i in range(1 if a.one else a.programs)]
        probes = [ex.submit(one_probe, ironc, p, a.seed + i) for p in PROBES if p.base
                  for i in range(0 if a.one else a.cuts)]
        work += probes
        if not a.one:
            work += [ex.submit(one_handed, ironc, c, given, does) for c in HANDED for given in GIVEN
                     for does in (KEEPS, GIVES, PASSES)]
        for f in concurrent.futures.as_completed(work):
            r = f.result()
            for p in r.problems:
                print("FAIL " + p, flush=True)
            total.problems += r.problems
            for k in ("checks", "sliced", "broken", "clean", "told"):
                setattr(total, k, getattr(total, k) + getattr(r, k))
            for w, n in r.why.items():
                total.why[w] = total.why.get(w, 0) + n
    for w, n in sorted(total.why.items(), key=lambda x: -x[1]):
        print("  whole program, though it was right, %5d times: %s" % (n, w.decode(errors="replace")))
    if not total.sliced and not a.one:
        print("FAIL no program was answered from a slice: the test shows nothing")
        raise SystemExit(1)
    turned = sum(f.result().broken for f in probes)
    if probes and not turned:
        print("FAIL no probe had anything to report")
        raise SystemExit(1)
    if total.problems:
        print("%d problems, %d states, %d from a slice" % (len(total.problems), total.checks, total.sliced))
        raise SystemExit(1)
    print("check_ifaces_edits OK: %d states checked, %d with nothing to report, %d of them answered "
          "from a slice; %d with errors answered from one; %d errors in a file that was not "
          "edited, or was, found" % (total.checks, total.clean, total.sliced, total.told, turned))


if __name__ == "__main__":
    main()
