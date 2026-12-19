#!/usr/bin/env python3
"""Run `ironc check` under UBSan in trap mode over every test program (#2040).

The nightly fuzz job builds with the runner's system clang, and recent
clang releases stopped reporting some undefined behaviour (null pointer
plus zero in C) that clang 18 still reports. The pinned toolchain cannot
see that class, so the sanitizer builds of ci.yml and of a developer pass
while the nightly fuzz targets stop on their seed corpus. This sweep
builds ironc with an older clang in trap mode (no sanitizer runtime
needed) and checks every .iron file under tests/, plus the empty file with
the whole prelude analysed, so such a stop shows before the nightly.

Usage: scripts/ci/ubsan_trap_sweep.py [--clang CLANG] [--build-dir DIR]
                                      [--jobs N] [--no-build] [--ironc PATH]

Exit status: 0 when no run traps, 1 when one does, 77 when CLANG does not
report null pointer arithmetic (the sweep would prove nothing), 2 on a
build failure. Exit codes 0 and 1 of ironc are both fine (many fixtures
are meant to be rejected); other signals and timeouts are printed but do
not fail the sweep.
"""
import argparse
import concurrent.futures
import os
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TIMEOUT = 120
PROBE = (
    "int main(int argc, char **argv) {\n"
    "    char **p = argc > 100 ? argv : 0;\n"
    "    char **q = p + (argc - 1);\n"
    "    return q == 0 ? 0 : 3;\n"
    "}\n"
)
FLAGS = "-fsanitize=undefined -fsanitize-trap=undefined -fno-omit-frame-pointer"


def clang_reports_null_plus_zero(clang, tmp):
    src = os.path.join(tmp, "probe.c")
    exe = os.path.join(tmp, "probe")
    with open(src, "w") as f:
        f.write(PROBE)
    r = subprocess.run([clang, "-O0", "-fsanitize=pointer-overflow",
                        "-fsanitize-trap=pointer-overflow", src, "-o", exe],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stderr)
        sys.exit("ubsan_trap_sweep: cannot compile the probe with " + clang)
    r = subprocess.run([exe], capture_output=True, timeout=30)
    return r.returncode == -signal.SIGILL


def build(clang, build_dir, jobs):
    cfg = ["cmake", "-S", ROOT, "-B", build_dir, "-G", "Ninja",
           "-DCMAKE_BUILD_TYPE=Debug", "-DIRON_SYSTEM_COMPILER=ON",
           "-DCMAKE_C_COMPILER=" + clang, "-DCMAKE_C_FLAGS=" + FLAGS]
    if subprocess.run(cfg, stdout=subprocess.DEVNULL).returncode != 0:
        sys.exit(2)
    if subprocess.run(["ninja", "-C", build_dir, "-j", str(jobs), "ironc"]).returncode != 0:
        sys.exit(2)
    return os.path.join(build_dir, "ironc")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--clang", default="clang")
    ap.add_argument("--build-dir", default=os.path.join(ROOT, "build-ubsan-trap"))
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--no-build", action="store_true", help="use the ironc already in --build-dir")
    ap.add_argument("--ironc", help="ironc to run (implies --no-build)")
    args = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="ubsan-trap-")
    try:
        if not args.ironc and not clang_reports_null_plus_zero(args.clang, tmp):
            print("skipped: this clang does not report null pointer arithmetic")
            return 77
        if args.ironc:
            ironc = os.path.abspath(args.ironc)
        elif args.no_build:
            ironc = os.path.join(os.path.abspath(args.build_dir), "ironc")
        else:
            ironc = build(args.clang, os.path.abspath(args.build_dir), args.jobs)

        empty = os.path.join(tmp, "empty.iron")
        open(empty, "w").close()
        runs = [(f, {}) for f in sorted(
            os.path.join(d, n) for d, _, fs in os.walk(os.path.join(ROOT, "tests"))
            for n in fs if n.endswith(".iron"))]
        runs.append((empty, {"IRON_STDLIB_WHOLE": "1"}))

        def one(item):
            path, extra = item
            env = dict(os.environ, **extra)
            cwd = tempfile.mkdtemp(dir=tmp)
            try:
                r = subprocess.run([ironc, "check", path], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, timeout=TIMEOUT, cwd=cwd, env=env)
                return item, r.returncode
            except subprocess.TimeoutExpired:
                return item, "timeout"
            finally:
                shutil.rmtree(cwd, ignore_errors=True)

        def name(item):
            path, extra = item
            rel = os.path.relpath(path, ROOT) if path.startswith(ROOT) else "<empty file>"
            return " ".join(f"{k}={v}" for k, v in extra.items()) + (" " if extra else "") + rel

        traps, other, counts = [], [], {}
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
            for item, rc in ex.map(one, runs):
                counts[rc] = counts.get(rc, 0) + 1
                if rc == -signal.SIGILL:
                    traps.append(name(item))
                elif rc not in (0, 1):
                    other.append(f"{rc} {name(item)}")
        for line in other:
            print("not a trap, not counted: " + line)
        for line in traps:
            print("TRAP " + line)
        summary = ", ".join(f"{k}: {v}" for k, v in sorted(counts.items(), key=lambda kv: str(kv[0])))
        print(f"ubsan_trap_sweep: {len(runs)} runs ({summary}); {len(traps)} trapped")
        return 1 if traps else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
