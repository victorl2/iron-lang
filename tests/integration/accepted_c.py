#!/usr/bin/env python3
"""The C of every program `ironc check` accepts compiles (#2454).

A program the checker accepts and the C compiler refuses is the most
frequent kind of bug this compiler has had. The suites build a program in
the one way they run it; this gate takes every .iron file of tests/ and
examples/ that `ironc check` accepts and compiles its C two ways:

  default   the C of `ironc build`
  debug     the C of `ironc build --debug`, which names more types. It also
            stops integer overflow, at compile time in a `comptime` call
            (E0232); a program written to wrap there is built with
            --no-check-overflow beside --debug.

Nothing is linked or run: clang reads the C with -fsyntax-only and the
flags of `ironc build`, which finds an undeclared name, a type used before
its declaration and an incompatible type at a fraction of the cost of a
build. A program that `check` accepts and `build --emit-c` refuses fails
the gate as well.

accepted_c_known.txt lists the failures that are filed, one per line:
`<path> <mode> #<issue>`. The run fails when a failure is not listed, and
when a listed program passes (remove its line), so the list only shrinks.

Not covered: a package (a directory with an iron.toml, which `iron` builds),
a file that says `@multi-file` in its first lines, and a program that imports
ml where the ml package is not installed (the last line counts them).

Usage: accepted_c.py IRONC ROOT [--jobs N] [--only SUBSTR] [--shard I/N]
                     [--list-failures]
"""
import argparse
import collections
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile
import time

MODES = [("default", []), ("debug", ["--debug"])]
TIMEOUT = 600
NO_ML = "needs the ml backend package"
COMPTIME_OVERFLOW = "error[E0232]: comptime: integer overflow"
# Those of ironc (src/cli/build.c), without what only an object needs.
CFLAGS = ["-std=gnu17", "-fwrapv", "-fno-strict-aliasing", "-ffp-contract=off",
          "-Wno-integer-overflow", "-Wno-tautological-compare", "-Wno-psabi", "-fsyntax-only", "-DIRON_HAVE_OPENSSL=1"]


def run(cmd, cwd=None):
    env = dict(os.environ, IRON_OFFLINE="1")   # never download the ml package
    try:
        p = subprocess.run(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=TIMEOUT)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "error: no answer in %d s" % TIMEOUT


def programs(root):
    out = []
    for top in ("tests", "examples"):
        for d, subdirs, files in os.walk(os.path.join(root, top)):
            if "iron.toml" in files:
                subdirs[:] = []
                continue
            subdirs[:] = [s for s in subdirs if s != ".iron-build"]
            for f in files:
                if f.endswith(".iron"):
                    path = os.path.join(d, f)
                    with open(path, encoding="utf-8", errors="replace") as src:
                        head = "".join(src.readline() for _ in range(10))
                    if "@multi-file" not in head:
                        out.append(os.path.relpath(path, root).replace(os.sep, "/"))
    return sorted(out)


def first_error(text):
    for line in text.splitlines():
        m = re.search(r"\b(?:fatal )?error(?:\[E\d+\])?: .*", line)
        if m:
            return m.group(0)[:300]
    return text.strip()[-300:]


def examine(ironc, clang, root, rel):
    """(accepted, {mode: first error}) of one program; accepted is None when
    the program needs the ml package and there is none."""
    path = os.path.join(root, rel)
    failures = {}
    with tempfile.TemporaryDirectory(prefix="accepted_c") as work:
        rc, out = run([ironc, "check", path], cwd=work)
        if rc == 124:
            return True, {"check": out}
        if rc != 0:
            return False, {}
        for mode, flags in MODES:
            rc, out = run([ironc, "build", path, "--emit-c", "-o", mode] + flags, cwd=work)
            if rc != 0 and NO_ML in out:
                return None, {}
            if rc != 0 and mode == "debug" and COMPTIME_OVERFLOW in out:
                rc, out = run([ironc, "build", path, "--emit-c", "-o", mode, "--no-check-overflow"] + flags, cwd=work)
            c = os.path.join(work, ".iron-build", mode + ".c")
            if rc != 0 or not os.path.exists(c):
                failures[mode] = "no C: " + first_error(out)
                continue
            src = os.path.join(root, "src")
            rc, out = run([clang] + CFLAGS + ["-I" + src, "-I" + os.path.join(src, "vendor"),
                                              "-I" + os.path.join(src, "stdlib"), c], cwd=work)
            if rc != 0:
                failures[mode] = first_error(out)
    return True, failures


def read_known(path):
    known = {}
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.split("//")[0].strip()
            if not line:
                continue
            m = re.fullmatch(r"(\S+) (default|debug) #(\d+)", line)
            if not m:
                sys.exit("%s:%d: want `<path> <mode> #<issue>`" % (path, n))
            known[(m.group(1), m.group(2))] = m.group(3)
    return known


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("root")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--only")
    ap.add_argument("--shard", default="0/1")
    ap.add_argument("--list-failures", action="store_true")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    root = os.path.abspath(args.root)
    if not os.path.exists(ironc):
        sys.exit("no compiler at " + ironc)
    rc, tc = run([ironc, "toolchain", "path"])
    if rc != 0:
        sys.exit("ironc toolchain path: " + tc)
    clang = os.path.join(tc.strip(), "bin", "clang")
    known = read_known(os.path.join(root, "tests", "integration", "accepted_c_known.txt"))

    every = programs(root)
    shard, of = (int(x) for x in args.shard.split("/"))
    todo = [p for i, p in enumerate(every) if i % of == shard and (not args.only or args.only in p)]
    start = time.time()
    accepted = no_ml = 0
    found = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for rel, (ok, failures) in zip(todo, pool.map(
                lambda p: examine(ironc, clang, root, p), todo)):
            accepted += bool(ok)
            no_ml += ok is None
            for mode, why in failures.items():
                found[(rel, mode)] = why
    seconds = time.time() - start

    if args.list_failures:
        for (rel, mode), why in sorted(found.items()):
            print("%s %s #%s  %s" % (rel, mode, known.get((rel, mode), "?"), why))
    new = sorted(k for k in found if k not in known)
    ran = set(todo)
    gone = sorted(k for k in known if k not in found and k[0] in ran)
    absent = sorted(k for k in known if k[0] not in set(every))
    for k in new:
        print("NEW FAILURE %s %s: `ironc check` accepts it, then: %s" % (k[0], k[1], found[k]))
    for k in gone:
        print("PASSES NOW %s %s: remove its line (#%s) from accepted_c_known.txt" % (k[0], k[1], known[k]))
    for k in absent:
        print("NO SUCH PROGRAM %s: remove its line from accepted_c_known.txt" % k[0])
    causes = collections.Counter(known[k] for k in found if k in known)
    print("%d programs, %d accepted by check and compiled as C in %d modes, %d left out for want of the "
          "ml package, %.0f s: %d failures filed (%s), %d new"
          % (len(todo), accepted, len(MODES), no_ml, seconds, len(found) - len(new),
             ", ".join("#%s: %d" % c for c in sorted(causes.items())) or "none", len(new)))
    if not accepted and not args.only:
        print("FAIL: no program was accepted")
        return 1
    if new or gone or absent:
        print("accepted C FAILED")
        return 1
    print("accepted C OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
