#!/usr/bin/env python3
"""The corpus of conventional programs (#1782).

tests/conventional holds programs of the kind an application developer
writes: objects with methods, interfaces, enums and match, lists and maps,
strings, optionals, results, closures, tasks with channels and a mutex.

  accept/<area>/<name>.iron   a correct program, with <name>.expected (its stdout)
  packages/<name>/            a correct package (iron.toml, src/, expected)
  reject/<area>/<name>.iron   a program with an ordinary mistake; its first
                              line is `// expect: E0NNN` and the checker must
                              report that code with --borrow-check=on and strict;
                              `// expect: E0NNN every build` adds
                              --borrow-check=off (an error of a build
                              without the checker, as the turns of a parallel `for`)

Every correct program is checked in three modes (--borrow-check=off,
--borrow-check=on, --borrow-check=strict), built with the checker off, run
and its output compared; with --valgrind the binary also runs under valgrind. A failure
is one of:

  rejected:<mode>:<code>   a correct program the checker rejects
  c-failure                it checks and the C compiler or linker fails
  run:<what>               it builds and exits non-zero, or prints something else
  valgrind                 it runs and valgrind reports an error or a leak
  accepted:<mode>          a program with a mistake that the checker accepts

known.txt lists the failures that are filed, one per line:
`<path> <failure> #<issue>`. The run fails when a failure is not listed, and
when a listed one no longer happens (remove the line). It prints the rate
of wrongly rejected programs, which is the number this corpus measures.

Usage: run_corpus.py IRONC IRON CORPUS_DIR [--jobs N] [--valgrind] [--only SUBSTR]
                     [--shard I/N] [--list-failures]
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

MODES = [("off", ["--borrow-check=off"]), ("on", ["--borrow-check=on"]), ("strict", ["--borrow-check=strict"])]
CODE_RE = re.compile(r"error\[(E\d+)\]")
TIMEOUT = 120


def run(cmd, cwd=None, timeout=TIMEOUT, env=None):
    try:
        p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "", "timeout"


def first_code(text):
    m = CODE_RE.search(text)
    return m.group(1) if m else "E????"


def valgrind_failure(binary, cwd):
    rc, _out, err = run(["valgrind", "--quiet", "--error-exitcode=97", "--leak-check=full",
                         "--errors-for-leak-kinds=definite,indirect", binary], cwd=cwd, timeout=600)
    if rc == 97 or "ERROR SUMMARY" in err or "definitely lost" in err:
        return "valgrind"
    if rc != 0:
        return "valgrind"
    return None


def check_program(ironc, path, work, valgrind):
    """Failures of one correct single-file program."""
    failures = []
    detail = []
    for mode, flags in MODES:
        rc, out, err = run([ironc, "check", path] + flags)
        if rc != 0:
            failures.append("rejected:%s:%s" % (mode, first_code(out + err)))
            detail.append(err.strip() or out.strip())
    if any(f.startswith("rejected:off") for f in failures):
        return failures, detail
    binary = os.path.join(work, "prog")
    rc, out, err = run([ironc, "build", "--borrow-check=off", path, "-o", binary], cwd=work, timeout=600)
    if rc != 0:
        failures.append("c-failure")
        detail.append((err.strip() or out.strip())[-2000:])
        return failures, detail
    expected_path = path[:-len(".iron")] + ".expected"
    rc, out, err = run([binary], cwd=work)
    if rc != 0:
        failures.append("run:exit")
        detail.append("exit %d\n%s" % (rc, err.strip()[-2000:]))
    elif not os.path.exists(expected_path):
        failures.append("run:no-expected")
    else:
        with open(expected_path, encoding="utf-8") as f:
            expected = f.read()
        if out != expected:
            failures.append("run:output")
            detail.append("expected:\n%s\ngot:\n%s" % (expected, out))
    if valgrind and not any(f.startswith("run:") for f in failures):
        v = valgrind_failure(binary, work)
        if v:
            failures.append(v)
    return failures, detail


def check_package(iron, path, work, valgrind):
    """Failures of one correct package: a copy is built so the tree stays clean."""
    failures = []
    detail = []
    pkg = os.path.join(work, "pkg")
    shutil.copytree(path, pkg, ignore=shutil.ignore_patterns("target", "expected"))
    for mode, flags in MODES:
        rc, out, err = run([iron, "check"] + flags, cwd=pkg)
        if rc != 0:
            failures.append("rejected:%s:%s" % (mode, first_code(out + err)))
            detail.append(err.strip() or out.strip())
    if any(f.startswith("rejected:off") for f in failures):
        return failures, detail
    rc, out, err = run([iron, "build", "--borrow-check=off"], cwd=pkg, timeout=600)
    if rc != 0:
        failures.append("c-failure")
        detail.append((err.strip() or out.strip())[-2000:])
        return failures, detail
    name = None
    with open(os.path.join(pkg, "iron.toml"), encoding="utf-8") as f:
        m = re.search(r'^name\s*=\s*"([^"]+)"', f.read(), re.M)
        name = m.group(1)
    binary = os.path.join(pkg, "target", name)
    rc, out, err = run([binary], cwd=pkg)
    with open(os.path.join(path, "expected"), encoding="utf-8") as f:
        expected = f.read()
    if rc != 0:
        failures.append("run:exit")
        detail.append("exit %d\n%s" % (rc, err.strip()[-2000:]))
    elif out != expected:
        failures.append("run:output")
        detail.append("expected:\n%s\ngot:\n%s" % (expected, out))
    elif valgrind:
        v = valgrind_failure(binary, pkg)
        if v:
            failures.append(v)
    return failures, detail


def check_mistake(ironc, path):
    """Failures of one program with a mistake: every borrow-checked mode must report the code."""
    with open(path, encoding="utf-8") as f:
        first = f.readline()
    m = re.match(r"//\s*expect:\s*(E\d+)(\s+every build)?", first)
    if not m:
        return ["no-expect-line"], []
    want = m.group(1)
    failures = []
    detail = []
    for mode, flags in (MODES if m.group(2) else MODES[1:]):
        rc, out, err = run([ironc, "check", path] + flags)
        codes = set(CODE_RE.findall(out + err))
        if rc == 0:
            failures.append("accepted:%s" % mode)
        elif want not in codes:
            failures.append("other-code:%s:%s" % (mode, first_code(out + err)))
            detail.append(err.strip())
    return failures, detail


def one(job):
    kind, path, rel, args = job
    work = tempfile.mkdtemp(prefix="iron-conv-")
    try:
        if kind == "accept":
            failures, detail = check_program(args.ironc, path, work, args.valgrind)
        elif kind == "package":
            failures, detail = check_package(args.iron, path, work, args.valgrind)
        else:
            failures, detail = check_mistake(args.ironc, path)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return kind, rel, failures, detail


def collect(corpus):
    jobs = []
    for sub, kind in (("accept", "accept"), ("reject", "reject")):
        root = os.path.join(corpus, sub)
        for d, _dirs, files in sorted(os.walk(root)):
            for name in sorted(files):
                if name.endswith(".iron"):
                    p = os.path.join(d, name)
                    jobs.append((kind, p, os.path.relpath(p, corpus)))
    root = os.path.join(corpus, "packages")
    if os.path.isdir(root):
        for name in sorted(os.listdir(root)):
            p = os.path.join(root, name)
            if os.path.exists(os.path.join(p, "iron.toml")):
                jobs.append(("package", p, os.path.relpath(p, corpus)))
    return jobs


def read_known(corpus):
    known = {}
    path = os.path.join(corpus, "known.txt")
    if not os.path.exists(path):
        return known
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("//"):
                continue
            parts = line.split()
            if len(parts) < 3 or not re.fullmatch(r"#\d+", parts[2]):
                sys.exit("known.txt: every line is `<path> <failure> #<issue>`: %s" % line)
            known.setdefault(parts[0], set()).add(parts[1])
    return known


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("iron")
    ap.add_argument("corpus")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--valgrind", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--shard", default="")
    ap.add_argument("--list-failures", action="store_true",
                    help="print every failure with the compiler's output and exit 0")
    args = ap.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    args.iron = os.path.abspath(args.iron)
    corpus = os.path.abspath(args.corpus)

    if args.valgrind and shutil.which("valgrind") is None:
        print("conventional corpus SKIPPED: valgrind is not installed")
        return 0
    jobs = [j for j in collect(corpus) if args.only in j[2]]
    if args.shard:
        i, n = (int(x) for x in args.shard.split("/"))
        jobs = [j for k, j in enumerate(jobs) if k % n == i]
    if not jobs:
        sys.exit("no programs found under %s" % corpus)
    known = read_known(corpus)

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for r in pool.map(one, [(k, p, rel, args) for k, p, rel in jobs]):
            results.append(r)

    correct = [r for r in results if r[0] in ("accept", "package")]
    mistakes = [r for r in results if r[0] == "reject"]
    by_failure = {}
    unexpected = []
    fixed = []
    for kind, rel, failures, detail in results:
        got = set(failures)
        if args.valgrind:
            listed = known.get(rel, set())
        else:
            listed = {f for f in known.get(rel, set()) if f != "valgrind"}
        for f in sorted(got):
            by_failure.setdefault(f, []).append(rel)
        for f in sorted(got - listed):
            unexpected.append((rel, f, detail))
        for f in sorted(listed - got):
            fixed.append((rel, f))

    def rate(pred):
        n = sum(1 for r in correct if any(pred(f) for f in r[2]))
        return n, (100.0 * n / len(correct) if correct else 0.0)

    print("conventional corpus: %d correct programs, %d programs with a mistake" % (len(correct), len(mistakes)))
    for mode, _flags in MODES:
        n, pct = rate(lambda f, mode=mode: f.startswith("rejected:%s:" % mode))
        print("  wrongly rejected, %-7s: %3d of %d (%.2f%%)" % (mode, n, len(correct), pct))
    n, pct = rate(lambda f: f == "c-failure")
    print("  checks, fails in C       : %3d of %d (%.2f%%)" % (n, len(correct), pct))
    n, pct = rate(lambda f: f.startswith("run:"))
    print("  wrong at run time        : %3d of %d (%.2f%%)" % (n, len(correct), pct))
    if args.valgrind:
        n, pct = rate(lambda f: f == "valgrind")
        print("  valgrind error or leak   : %3d of %d (%.2f%%)" % (n, len(correct), pct))
    n = sum(1 for r in mistakes if any(f.startswith("accepted:") for f in r[2]))
    print("  mistakes accepted        : %3d of %d" % (n, len(mistakes)))
    for f in sorted(by_failure):
        print("  %-28s %3d  %s" % (f, len(by_failure[f]), by_failure[f][0]))

    if args.list_failures:
        for kind, rel, failures, detail in results:
            if failures:
                print("== %s: %s" % (rel, " ".join(failures)))
                for d in detail[:1]:
                    print("\n".join(d.split("\n")[:12]))
        return 0

    status = 0
    for rel, f, detail in unexpected:
        print("FAIL: %s: %s (not in known.txt)" % (rel, f))
        for d in detail:
            print(d)
        status = 1
    for rel, f in fixed:
        print("FAIL: %s: %s is listed in known.txt and no longer happens: remove the line" % (rel, f))
        status = 1
    if status == 0:
        print("conventional corpus OK")
    return status


if __name__ == "__main__":
    sys.exit(main())
