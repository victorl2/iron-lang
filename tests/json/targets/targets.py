#!/usr/bin/env python3
"""targets.py - the json module gives the same answers on every target (#3343).

usage: targets.py IRONC OUTDIR SEED COUNT [--web auto|require|off]
                  [--only NAME,...] [--batch FILE] [--ironc-flag FLAG]

Builds observe.iron several times and runs each program over the same
documents:

    scalar     --simd=off          the reference: no vector code
    baseline   --simd=baseline     SIMD at the baseline of the machine
    dispatch   (the default)       SIMD chosen when the program starts
    web        --target=web        WebAssembly with SIMD128, run by node
    web-scalar --target=web --simd=off

Each prints for every document the value or the error (variant, byte offset,
line, column, what it keeps, the text of Json.describe) of the tree parser,
the tape, the vector scanner and the reader, the validator's verdict, the
text the value is written as, and the same under small limits. Every line
must be the scalar line, byte for byte. A program that dies fails too.

The documents are a corpus of fixed shape at the edges of the 64-byte blocks
the vector code reads (block_cases) and COUNT random ones: gen.py's
documents and their mutants, moved by a prefix so that they cross a block
edge at every offset, some of them longer than the 8192 bytes from which the
validator uses another scanner.

The web builds need `emcc` (the version in .emsdk-version) and `node` on
PATH. `--web auto` (the default) leaves them out when they are missing and
says so; `require` fails.

A document two builds disagree about is written to OUTDIR/fail/N.json, with
the lines of both and what is different in N.txt. Exit status 1 when there
is one, 2 when a program does not build.
"""
import argparse
import os
import random
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "fuzz"))
import gen  # noqa: E402

FIELDS = ("tree", "tape", "vector", "reader", "validate", "text", "small limits")
BUILDS = {
    "scalar": ["--simd=off"],
    "baseline": ["--simd=baseline"],
    "dispatch": [],
    "web": ["--target=web", "--simd=baseline"],
    "web-scalar": ["--target=web", "--simd=off"],
}
BLOCK = 64
BATCH = 4 << 20  # bytes given to one run: a web program has 256 MB of memory

# What is put across a block edge: characters of every width, escapes of
# every form, and what is wrong in a string. Bytes as they stand between the
# quotes.
GOOD = ["é", "漢", "\U0001F33F", "\\n", '\\"', "\\\\", "\\\\\\\\", '\\\\\\"', "\\/", "\\u0041", "\\u00e9",
        "\\u6f22", "\\ud83c\\udf3f", "\\u0000", "é\\n漢", "\x7f"]
BAD = [b"\x80", b"\xc3", b"\xc0\x80", b"\xe6\xbc", b"\xed\xa0\x80", b"\xf0\x9f\x8c", b"\xf4\x90\x80\x80",
       b"\xe0\x80\x80", b"\xf0\x80\x80\x80", b"\xf5\x80\x80\x80", b"\xff",
       b"\\x", b"\\u12", b"\\u12g4", b"\\ud83c", b"\\ud83cx", b"\\ud83c\\n", b"\\udf3f", b"\n", b"\x00", b"\x1f"]


def block_cases():
    """The fixed corpus. The offsets are those where the piece starts, ends
    or lies across the edge after the first or the second block."""
    out = []
    pieces = [g.encode() for g in GOOD] + BAD
    for edge in (BLOCK, 2 * BLOCK):
        for piece in pieces:
            for at in range(edge - len(piece) - 1, edge + 2):
                # alone in a string that starts the document
                out.append(b'["' + b"a" * (at - 2) + piece + b'", 1]')
                # after characters that are not ASCII: the column is not the offset
                lead = "é".encode() * ((at - 2) // 2) + b"a" * ((at - 2) % 2)
                out.append(b'["' + lead + piece + b'",\n2]')
        # in a string that goes on for blocks, which other code scans; of a
        # letter that is an escape after a backslash, so that a byte read
        # from the wrong place is taken for a good one
        for piece in pieces:
            for at in range(edge - len(piece) - 1, edge + 2):
                out.append(b'["' + b"b" * (at - 2) + piece + b"b" * 200 + b'"]')
                out.append(b'["' + b"b" * (at + 62) + piece + b"b" * 200 + b'"]')
        # an error outside a string, after text of several bytes per character
        for at in range(edge - 3, edge + 3):
            for wrong in (b"]", b"tru", b"01", b"1.", b"1e999", b"{1", b"\xc3\xa9", b"-", b"", b",", b'"x'):
                for ch, width in (("a", 1), ("é", 2), ("漢", 3), ("\U0001F33F", 4)):
                    fill = at - 5
                    text = (ch * (fill // width)).encode() + b"a" * (fill % width)
                    out.append(b'["' + text + b'",\n' + wrong)
        # tokens and white space that end at the edge
        for at in range(edge - 2, edge + 3):
            for token in (b"true", b"false", b"null", b"-12.5e3", b"9223372036854775808", b'"k"', b"[]", b"{}"):
                out.append(b"[" + b" " * (at - 1 - len(token)) + token + b"]")
                out.append(b"[" + b" " * (at - 1 - len(token)) + token + b" x]")
                out.append(b'{"' + b"k" * (at - 5) + b'":' + token + b"}")
        # a run of backslashes over the edge, of odd and of even length
        for n in range(1, 9):
            for at in range(edge - n, edge + 1):
                out.append(b'["' + b"a" * (at - 2) + b"\\" * n + b'","' + b"b" * 9 + b'"]')
        # the end of the input at each side of the edge
        whole = ('["' + "é\\n漢" * 40).encode()
        out += [whole[:n] for n in range(edge - 3, edge + 4)]
        out += [whole[:n] + b'"]' for n in range(edge - 6, edge + 4)]
    # the same past the size from which the validator reads whole blocks
    row = '{"name":"é漢","t":"a\\u00e9\\\\","n":-1.5e2},\n'.encode()
    long = b"[" + row * 210
    for pad in range(0, BLOCK, 7):
        for tail in (b"1]", b"1", b'"\xc3"]', b'"\\ud83c"]', b"1}", b'"\\u6f22\\n"]', b"[01]]"):
            out.append(long + b" " * pad + tail)
    return out


def shifted(r, doc):
    """doc as an element after a string that moves it to another offset."""
    k = r.random()
    if k < 0.3:
        return doc
    ch = r.choice(["a", "é", "漢", "\U0001F33F", " "])
    lead = (ch * r.randrange(0, 80)).encode()
    if k > 0.97:
        lead *= r.randrange(30, 120)
    return b'["' + lead + b'",' + r.choice([b"", b"\n", b" "]) + doc + b"]"


def random_cases(seed, count):
    r = random.Random("json-targets-%d" % seed)
    g = gen.Gen(r)
    out = []
    for _ in range(count):
        doc = shifted(r, g.document())
        if r.random() < 0.5:
            doc = g.mutate(doc)
        out.append(doc)
    return out


def build(ironc, name, work, extra):
    """The command that runs observe.iron built as `name`, or None."""
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, "observe.iron")
    shutil.copy(os.path.join(HERE, "observe.iron"), src)
    env = dict(os.environ)
    web = name.startswith("web")
    if web:
        # node reads the batch from the real file system
        env["EMCC_CFLAGS"] = (env.get("EMCC_CFLAGS", "") + " -sNODERAWFS=1").strip()
        cmd = [ironc, "build", "--release"] + BUILDS[name] + extra + [src]
    else:
        cmd = [ironc, "build"] + BUILDS[name] + extra + [src, "-o", os.path.join(d, "observe.bin")]
    b = subprocess.run(cmd, cwd=d, env=env, capture_output=True, text=True, errors="replace")
    exe = os.path.join(d, "dist", "web", "index.js") if web else os.path.join(d, "observe.bin")
    if b.returncode != 0 or not os.path.exists(exe):
        print("targets: building %s failed\n%s" % (name, (b.stdout + b.stderr)[-4000:]))
        return None
    return ["node", exe] if web else [exe]


def lines_of(cmd, cwd):
    """number of the document in the batch -> its line; the exit status; the
    end of stderr. The output goes to a file: node drops what it prints to a
    pipe that is full."""
    out = os.path.join(cwd, "lines.txt")
    with open(out, "wb") as f:
        r = subprocess.run(cmd, cwd=cwd, stdout=f, stderr=subprocess.PIPE)
    lines = {}
    with open(out, encoding="utf-8", errors="replace") as f:
        for l in f.read().split("\n"):
            n, tab, rest = l.partition("\t")
            if tab and n.isdigit():
                lines[int(n)] = rest
    return lines, r.returncode, " ".join(r.stderr.decode("utf-8", "replace").split())[-300:]


def observe(cmd, docs, cwd):
    """One line per document, from as many runs as it takes. When the program
    dies, the document it died on has a line that says so."""
    out, deaths = [], 0
    while len(out) < len(docs):
        if deaths == 20:
            return out + ["not run"] * (len(docs) - len(out))
        some, size = [], 0
        while len(out) + len(some) < len(docs) and size < BATCH:
            some.append(docs[len(out) + len(some)])
            size += len(some[-1])
        with open(os.path.join(cwd, "batch.hex"), "w") as f:
            f.writelines((d.hex() or "-") + "\n" for d in some)
        lines, rc, err = lines_of(cmd, cwd)
        done = len(some)
        if rc != 0:
            deaths += 1
            done = min(max(lines, default=-1) + 1, len(some) - 1)
            lines[done] = "DIED (exit %d) %s" % (rc, err)
            done += 1
        out += [lines.get(i, "no line printed") for i in range(done)]
    return out


def explain(a, b):
    """Which fields of two lines differ."""
    x, y = a.split("\t"), b.split("\t")
    if len(x) != len(FIELDS) or len(y) != len(FIELDS):
        return "the whole line"
    return ", ".join(n for n, p, q in zip(FIELDS, x, y) if p != q)


def run(ironc, outdir, seed, count, web="auto", only=None, batch=None, extra=()):
    ironc, outdir = os.path.abspath(ironc), os.path.abspath(outdir)
    names = [n for n in BUILDS if n == "scalar" or not only or n in only]
    if web == "off":
        names = [n for n in names if not n.startswith("web")]
    elif not (shutil.which("emcc") and shutil.which("node")):
        if web == "require":
            print("targets: --web require, and emcc or node is not on PATH")
            return 2
        names = [n for n in names if not n.startswith("web")]
        print("targets: no emcc and node on PATH, the WebAssembly builds are left out")
    work = os.path.join(outdir, "work")
    fail = os.path.join(outdir, "fail")
    shutil.rmtree(work, ignore_errors=True)
    shutil.rmtree(fail, ignore_errors=True)
    os.makedirs(work)
    if batch:
        with open(batch) as f:
            docs = [b"" if l == "-" else bytes.fromhex(l) for l in f.read().split("\n") if l]
    else:
        docs = block_cases() + random_cases(seed, count)
    results = {}
    for name in names:
        cmd = build(ironc, name, work, list(extra))
        if cmd is None:
            return 2
        results[name] = observe(cmd, docs, os.path.join(work, name))
    ref = results["scalar"]
    bad = 0
    for i, doc in enumerate(docs):
        others = [n for n in names if results[n][i] != ref[i]]
        died = not ref[i].startswith(("OK", "ERR"))
        if not others and not died:
            continue
        if bad < 50:
            os.makedirs(fail, exist_ok=True)
            with open(os.path.join(fail, "%d.json" % bad), "wb") as f:
                f.write(doc)
            with open(os.path.join(fail, "%d.txt" % bad), "w", encoding="utf-8") as f:
                f.write("document %d, %d bytes\nscalar: %s\n" % (i, len(doc), ref[i]))
                for n in others:
                    f.write("%s differs in %s: %s\n" % (n, explain(ref[i], results[n][i]), results[n][i]))
        if bad < 10:
            what = "; ".join("%s differs in %s" % (n, explain(ref[i], results[n][i])) for n in others)
            print("DIFFERENT %s/%d.json (%d bytes): %s" % (fail, bad, len(doc), what or "no build answers"))
            print("    scalar: %s" % ref[i][:300])
            for n in others:
                print("    %s: %s" % (n, results[n][i][:300]))
            print("    hex: %s" % doc.hex()[:400])
        bad += 1
    shutil.rmtree(work, ignore_errors=True)
    accepted = sum(l.startswith("OK") for l in ref)
    print("targets: %s: %d documents (%d accepted), %d different" %
          (", ".join(names), len(docs), accepted, bad))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("ironc")
    ap.add_argument("outdir")
    ap.add_argument("seed", type=int)
    ap.add_argument("count", type=int)
    ap.add_argument("--web", choices=("auto", "require", "off"), default="auto")
    ap.add_argument("--only", help="the builds to compare with scalar, separated by commas")
    ap.add_argument("--batch", help="these documents instead (one per line, hex)")
    ap.add_argument("--ironc-flag", action="append", default=[], help="passed to every build")
    a = ap.parse_args()
    sys.exit(run(a.ironc, a.outdir, a.seed, a.count, a.web, a.only and a.only.split(","), a.batch, a.ironc_flag))


if __name__ == "__main__":
    main()
