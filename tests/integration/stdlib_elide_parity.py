#!/usr/bin/env python3
"""The standard library bodies a program cannot reach are left out of its
analysis (#1288, src/analyzer/stdlib_reach.h). This test holds that to
"nothing changes":

    stdlib_elide_parity.py IRONC SRC_DIR [-j N] [--limit N]

For every .iron file under tests/, examples/ and apps/ of SRC_DIR:

  1. `ironc check FILE` prints the same, byte for byte, and exits the
     same, with the bodies left out and analyzed whole
     (IRON_STDLIB_WHOLE=1);
  2. `ironc check --borrow-check=on --report-borrow=json FILE` the same:
     the diagnostics byte for byte, and in the report every function the
     program reaches has the same stamp, summary, violations and the rest.
     A function whose body was left out is reported as foreign there
     (IRON_STDLIB_ELIDE_REPORT=1 keeps the elision under the report) and
     is left out of the comparison, as is a generic instance only a
     left-out body asks for; nothing else may differ.

A program whose kept code reaches a left-out body is analyzed again whole
(a fall-back); the count is printed, and a fall-back must give the whole
analysis' output, which 1 and 2 check. Then:

  3. the standard library checked whole (every module imported, and
     raylib) prints nothing: an error or warning in a body that no
     program reaches is still caught here. (Only that the two programs do
     not use what they import, W0611, is not about the library.)
  4. IRON_STDLIB_ELIDE_ALL=1 (every body left out) on a program that
     calls into json falls back, prints what the whole analysis does, and
     the borrow check's statistics (IRON_BORROW_TRACE) count one fall-back;
  5. `ironc build --emit-c` leaves nothing out: the C is made from the
     whole library, as before;
  6. a method of a library object called only through a value of an
     interface it implements (MlLinear.forward through MlLayer) is kept,
     or the analysis falls back: dynamic dispatch reaches it;
  7. the same for an interface of the program's own that a library type
     implements through the program's `patch object T impl I`
     (Duration.to_ms through Millis, #1448).
"""
import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import tempfile

TIMEOUT = 600
UNUSED_IMPORT = re.compile(rb"^warning\[W0611\]: unused import '\w+'\n(?:.+\n)+", re.M)

# MlLinear.forward is called only through an MlLayer value.
DISPATCH = """import ml

func apply(l: MlLayer, x: Tensor) -> Bool {
    match l.forward(x) {
        MlResult.Ok(y) -> return y.numel() == 2
        MlResult.Err(e) -> return false
    }
}

func main() {
    match MlLinear.new(4, 2) {
        MlResult.Ok(l) -> {
            match Ml.zeros([1, 4]) {
                MlResult.Ok(x) -> println("{apply(l, x)}")
                MlResult.Err(e) -> println(e.to_string())
            }
        }
        MlResult.Err(e) -> println(e.to_string())
    }
}
"""

# A library type made to implement the program's interface by the
# program's own patch; its method is called only through that interface.
PATCH = """import time

interface Millis {
    readonly func to_ms() -> Int
}

patch object Duration impl Millis {}

func total(m: Millis) -> Int {
    return m.to_ms()
}

func main() {
    println("{total(Duration.seconds(2))}")
}
"""


def run(ironc, args, path, env_extra, cwd):
    env = dict(os.environ)
    for k in ("IRON_STDLIB_WHOLE", "IRON_STDLIB_ELIDE_ALL", "IRON_STDLIB_ELIDE_REPORT",
              "IRON_STDLIB_TRACE"):
        env.pop(k, None)
    env.update(env_extra)
    try:
        p = subprocess.run([ironc, "check"] + args + [path], cwd=cwd, env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return None, b"", b"timeout"
    return p.returncode, p.stdout, p.stderr


def strip_trace(err):
    lines = err.split(b"\n")
    fallbacks = sum(1 for l in lines if l.startswith(b"stdlib-elide: fall-back"))
    kept = b"\n".join(l for l in lines if not l.startswith(b"stdlib-elide: "))
    return kept, fallbacks


def report_diff(whole, elided):
    """What differs between two --report-borrow=json reports, for the
    functions reached; [] when nothing."""
    try:
        w = json.loads(whole)["functions"]
        e = json.loads(elided)["functions"]
    except (ValueError, KeyError):
        return ["report not JSON"]
    key = lambda f: (f.get("file"), f.get("line"), f.get("name"))
    wm = {key(f): f for f in w}
    em = {key(f): f for f in e}
    out = []
    # A generic instance that only a left-out body asks for is made only
    # whole; nothing kept reaches it (else the kept code would ask for it).
    only = set(em) - set(wm)
    if only:
        out.append("functions only with elision: %s" % sorted(only, key=str)[:5])
    for k, ef in em.items():
        wf = wm.get(k)
        if wf is None:
            continue
        if ef.get("stamp") == "foreign" and wf.get("stamp") != "foreign":
            continue   # left out: not reached
        if ef != wf:
            out.append("%s: whole %s, elided %s" % (k, wf, ef))
    return out


def one(ironc, src, rel):
    path = os.path.join(src, rel)
    problems = []
    with tempfile.TemporaryDirectory(prefix="iron-elide-") as cwd:
        wc, wo, we = run(ironc, [], path, {"IRON_STDLIB_WHOLE": "1"}, cwd)
        ec, eo, ee = run(ironc, [], path, {"IRON_STDLIB_TRACE": "1"}, cwd)
        ee, fb = strip_trace(ee)
        if (wc, wo, we) != (ec, eo, ee):
            problems.append("check differs (exit %s / %s)\n--- whole\n%s\n--- elided\n%s" %
                            (wc, ec, (wo + we)[-1500:].decode(errors="replace"),
                             (eo + ee)[-1500:].decode(errors="replace")))
        args = ["--borrow-check=on", "--report-borrow=json"]
        wc, wo, we = run(ironc, args, path, {"IRON_STDLIB_WHOLE": "1"}, cwd)
        ec, eo, ee = run(ironc, args, path, {"IRON_STDLIB_TRACE": "1",
                                             "IRON_STDLIB_ELIDE_REPORT": "1"}, cwd)
        ee, fb2 = strip_trace(ee)
        if (wc, we) != (ec, ee):
            problems.append("borrow check differs (exit %s / %s)\n--- whole\n%s\n--- elided\n%s" %
                            (wc, ec, we[-1500:].decode(errors="replace"),
                             ee[-1500:].decode(errors="replace")))
        elif wo.strip() or eo.strip():
            for d in report_diff(wo, eo)[:5]:
                problems.append("report: " + d)
    return rel, problems, fb + fb2


def corpus(src):
    files = []
    for top in ("tests", "examples", "apps"):
        for root, _dirs, names in os.walk(os.path.join(src, top)):
            for n in names:
                if n.endswith(".iron"):
                    files.append(os.path.relpath(os.path.join(root, n), src))
    return sorted(files)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--limit", type=int, default=0)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    files = corpus(a.src)
    if a.limit:
        files = files[:a.limit]
    fails = 0
    fallbacks = 0
    fell = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for rel, problems, fb in ex.map(lambda f: one(ironc, a.src, f), files):
            if fb:
                fallbacks += 1
                fell.append(rel)
            for p in problems:
                print("FAIL %s: %s" % (rel, p))
                fails += 1

    # 3. The library itself, whole, is clean.
    with tempfile.TemporaryDirectory(prefix="iron-elide-") as cwd:
        for rel in ("tests/integration/borrow_stdlib/all_modules.iron",
                    "tests/integration/borrow_stdlib/raylib.iron"):
            rc, out, err = run(ironc, [], os.path.join(a.src, rel),
                               {"IRON_STDLIB_WHOLE": "1", "IRON_ML_NO_PRUNE": "1"}, cwd)
            err = UNUSED_IMPORT.sub(b"", err)
            if rc != 0 or out or err.strip():
                print("FAIL the standard library checked whole (%s) is not clean:\n%s" %
                      (rel, (out + err)[-2000:].decode(errors="replace")))
                fails += 1

        # 4. A fall-back gives the whole analysis.
        prog = os.path.join(cwd, "uses_json.iron")
        with open(prog, "w") as f:
            f.write("import json\n\nfunc main() {\n"
                    "    val j = Json.parse(\"[1, 2]\").expect(\"valid JSON\")\n"
                    "    println(\"{j}\")\n}\n")
        whole = run(ironc, ["--borrow-check=on"], prog, {"IRON_STDLIB_WHOLE": "1"}, cwd)
        rc, out, err = run(ironc, ["--borrow-check=on"], prog,
                           {"IRON_STDLIB_ELIDE_ALL": "1", "IRON_STDLIB_TRACE": "1"}, cwd)
        err, fb = strip_trace(err)
        if fb != 1 or (rc, out, err) != whole:
            print("FAIL forced fall-back: %d fall-backs, output %r, whole %r" %
                  (fb, out + err, whole[1] + whole[2]))
            fails += 1
        # ... and the borrow check's statistics count it.
        _rc, _out, err = run(ironc, ["--borrow-check=on"], prog,
                             {"IRON_STDLIB_ELIDE_ALL": "1", "IRON_BORROW_TRACE": "1"}, cwd)
        counts = re.findall(rb"(\d+) fall-backs", err)
        if not counts or counts[-1] != b"1":
            print("FAIL forced fall-back: the statistics say %r" % counts)
            fails += 1

        # 5. The C is made from the whole library: a build leaves nothing out.
        _rc, _out, err = run(ironc, [], prog, {"IRON_STDLIB_TRACE": "1"}, cwd)
        if b"bodies elided" not in err:
            print("FAIL the check left nothing out of %s" % prog)
            fails += 1
        p = subprocess.run([ironc, "build", "--borrow-check=off", "--emit-c", prog, "-o", os.path.join(cwd, "p.c")],
                           cwd=cwd, env=dict(os.environ, IRON_STDLIB_TRACE="1"),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=TIMEOUT)
        if b"bodies elided" in p.stdout + p.stderr:
            print("FAIL --emit-c left standard library bodies out")
            fails += 1

        # 6. Dynamic dispatch reaches an implementor's method.
        prog = os.path.join(cwd, "dispatch.iron")
        with open(prog, "w") as f:
            f.write(DISPATCH)
        _rc, out, err = run(ironc, ["--borrow-check=on", "--report-borrow=json"], prog,
                            {"IRON_STDLIB_TRACE": "1", "IRON_STDLIB_ELIDE_REPORT": "1"}, cwd)
        _err, fb = strip_trace(err)
        try:
            stamps = {f.get("name"): f.get("stamp") for f in json.loads(out)["functions"]}
        except (ValueError, KeyError):
            stamps = {}
        if fb == 0 and stamps.get("MlLinear.forward") in (None, "foreign"):
            print("FAIL MlLinear.forward, called through MlLayer, was left out (stamp %r) "
                  "and the analysis did not fall back" % stamps.get("MlLinear.forward"))
            fails += 1
        if fb == 0 and stamps.get("MlConv2d.new") not in (None, "foreign"):
            print("FAIL MlConv2d.new, which nothing calls, was kept (stamp %r)" %
                  stamps.get("MlConv2d.new"))
            fails += 1

        # 7. The same through a program's patch of a library type.
        prog = os.path.join(cwd, "patch_impl.iron")
        with open(prog, "w") as f:
            f.write(PATCH)
        rc, out, err = run(ironc, ["--borrow-check=on", "--report-borrow=json"], prog,
                           {"IRON_STDLIB_TRACE": "1", "IRON_STDLIB_ELIDE_REPORT": "1"}, cwd)
        err_kept, fb = strip_trace(err)
        try:
            report = json.loads(out)
            stamps = {f.get("name"): f.get("stamp") for f in report["functions"]}
        except (ValueError, KeyError):
            report, stamps = None, {}
        if rc != 0 or report is None:
            print("FAIL the patch program does not check (exit %d): %s" %
                  (rc, err_kept.decode(errors="replace")[:400]))
            fails += 1
        elif fb == 0 and stamps.get("Duration.to_ms") in (None, "foreign"):
            print("FAIL Duration.to_ms, called through the program's Millis, was left out "
                  "(stamp %r) and the analysis did not fall back" % stamps.get("Duration.to_ms"))
            fails += 1
        if report is not None and fb == 0 and stamps.get("Duration.minutes") not in (None, "foreign"):
            print("FAIL Duration.minutes, which nothing calls, was kept (stamp %r)" %
                  stamps.get("Duration.minutes"))
            fails += 1
        # The two ways agree on it as on every program.
        whole = run(ironc, ["--borrow-check=on"], prog, {"IRON_STDLIB_WHOLE": "1"}, cwd)
        elided = run(ironc, ["--borrow-check=on"], prog, {}, cwd)
        if whole[0] != elided[0] or whole[1] != elided[1] or strip_trace(whole[2])[0] != strip_trace(elided[2])[0]:
            print("FAIL the patch program checks differently with bodies left out")
            fails += 1

    print("%d programs, %d analyzed again whole after reaching a left-out body%s" %
          (len(files), fallbacks, (": " + ", ".join(fell[:10])) if fell else ""))
    if fails:
        print("stdlib_elide_parity FAIL: %d" % fails)
        return 1
    print("stdlib_elide_parity OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
