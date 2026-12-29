#!/usr/bin/env python3
"""Programs of the corpus, built as one C file and cut into units (#3513).

Each program is built twice by a default build, with IRON_C_UNITS=off and
with IRON_C_UNITS=force (src/cli/c_units.h), and both have to print the same
and end the same. A forced cut that does not compile is an error of the
build, so every form of C the compiler writes for the sample is one the cut
understands.

  same_output.py IRONC [--per-dir N] [--jobs N] [--dev] [--valgrind] [PATH...]
"""
import argparse
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
# Directories of programs that must not build, or that a runner of their own
# builds with more than one file.
SKIP = re.compile(r"fail|reject|lsp|fuzz/corpus|/stub|diagnostics|/ml/")
# What differs between two runs of the same program.
NOISE = re.compile(rb"/tmp/[\w./-]+|0x[0-9a-f]+")


def corpus(per_dir):
    """The first programs of each directory in an order that is not theirs."""
    dirs = {}
    for p in sorted((ROOT / "tests").rglob("*.iron")):
        rel = str(p.relative_to(ROOT))
        if SKIP.search(rel) or not p.with_suffix(".expected").exists():
            continue
        dirs.setdefault(p.parent, []).append(p)
    out = []
    for files in dirs.values():
        files.sort(key=lambda p: hashlib.sha256(p.name.encode()).digest())
        out += files[:per_dir]
    return out


def run(cmd, cwd, env, limit):
    try:
        r = subprocess.run(cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=limit)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "timeout", b"", b""


def one(args, program):
    """None when the program does not build, else (units, message)."""
    work = Path(tempfile.mkdtemp(prefix="iron-units-"))
    try:
        got = {}
        units = 0
        for mode in ("off", "force"):
            env = dict(os.environ, IRON_C_UNITS=mode)
            env.pop("IRON_BUILD_KEY_FILE", None)
            exe = work / mode
            cmd = [args.ironc, "build", str(program), "-o", str(exe), "--verbose"]
            code, _, err = run(cmd + (["--dev"] if args.dev else []), program.parent, env, 900)
            if code != 0:
                if mode == "off":
                    return None
                return 0, "does not build cut into units:\n" + err.decode(errors="replace")[-1500:]
            m = re.search(rb"note: the program is cut into (\d+) units", err)
            units = int(m.group(1)) if m else 0
            cwd = work / (mode + ".d")
            cwd.mkdir()
            run_cmd = [str(exe)]
            if args.valgrind and mode == "force":
                run_cmd = ["valgrind", "-q", "--error-exitcode=99", "--leak-check=full",
                           "--errors-for-leak-kinds=definite", str(exe)]
            code, out, err = run(run_cmd, cwd, env, 300)
            if args.valgrind and mode == "force" and code == 99:
                return units, "valgrind: " + err.decode(errors="replace")[-1500:]
            got[mode] = (code, NOISE.sub(b"", out), b"" if args.valgrind else NOISE.sub(b"", err))
        if units == 0:
            return 0, "was not cut"
        if got["off"] != got["force"]:
            return units, "\n".join(f"{m}: {got[m][0]} {got[m][1][-400:]!r} {got[m][2][-400:]!r}" for m in got)
        return units, None
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc", type=lambda p: str(Path(p).resolve()))
    ap.add_argument("paths", nargs="*", type=lambda p: Path(p).resolve())
    ap.add_argument("--per-dir", type=int, default=1)
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--dev", action="store_true")
    ap.add_argument("--valgrind", action="store_true")
    args = ap.parse_intermixed_args()
    programs = []
    for p in args.paths:
        programs += sorted(p.glob("*.iron")) if p.is_dir() else [p]
    programs = programs or corpus(args.per_dir)
    same = skipped = 0
    failed = []
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for program, r in zip(programs, pool.map(lambda p: one(args, p), programs)):
            name = program.relative_to(ROOT) if program.is_relative_to(ROOT) else program
            if r is None:
                skipped += 1
                print(f"[SKIP] {name}: does not build", flush=True)
            elif r[1]:
                failed.append(name)
                print(f"[FAIL] {name}: {r[1]}", flush=True)
            else:
                same += 1
    print(f"{same} programs are the same cut into units, {len(failed)} are not, {skipped} do not build")
    for name in failed:
        print(f"  {name}")
    return 1 if failed or same == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
