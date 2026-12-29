#!/usr/bin/env python3
"""Measures the nine rows of Blood's compile-scale suite.

    python3 measure.py --iron build/iron --scale medium --work /tmp/scale
    python3 measure.py --iron build/iron --blood ~/bin/blood --arms iron,blood,cargo,go \\
        --blood-benchmarks ~/blood-benchmarks --scale large --work /tmp/scale --out table.json

Blood's own generator and edits (`gen_matrix.py`, `run_matrix.py`) write the
projects of the other arms. They are read from a checkout of its benchmark
repository, `--blood-benchmarks`; for Iron alone none is needed.

As in Blood's method every arm has its own caches in the work directory, a
cold row starts with none, and an edit writes a constant no run has seen. A
row has one warm-up and three timed runs; a cold row two timed runs, or as
many as `--cold`, and a command is stopped after 15 minutes. One thing runs at a time. The time is not all that decides
whether a row counts: a build has to give the checksum Blood publishes for
that edit, a test run has to pass, and the check of a changed signature has to
fail in the package that uses it. A row that does not is reported as wrong.

The development builds and the tests of Iron are made with `--dev`, without
optimization as those of the other arms are. `--default-build` leaves it out.
The command of each row is in the table that `--out` writes.
"""
import argparse
import json
import os
import platform
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

import gen_iron
from gen_iron import BASE_BODY_SALT, BASE_SIG_SALT, CHECKSUMS, EDIT_SALTS, SCALES, pkg

JOBS = 8
LIMIT_S = 900   # a command that takes longer is stopped and the row reported

# name, title, edit, command, cold
ROWS = [
    ("cold_build_dev", "cold development build", None, "build_dev", True),
    ("cold_build_release", "cold release build", None, "build_release", True),
    ("body_leaf_check", "body edit in the last package, check", "body_leaf", "check", False),
    ("body_mid_check", "body edit in the middle, check", "body_mid", "check", False),
    ("sig_mid_break_check", "breaking signature in the middle, check", "sig_mid_break", "check", False),
    ("body_leaf_build", "body edit in the last package, development build", "body_leaf", "build_dev", False),
    ("body_mid_build", "body edit in the middle, development build", "body_mid", "build_dev", False),
    ("body_leaf_test_one", "body edit in the last package, one test", "body_leaf", "test_leaf", False),
    ("test_unchanged", "tests, nothing changed", None, "test_all", False),
]


class Arm:
    """One compiler with its project, its caches and its commands."""

    def __init__(self, name, args, work):
        self.name, self.args, self.scale = name, args, args.scale
        self.cfg = SCALES[args.scale]
        self.last, self.mid = pkg(self.cfg["packages"] - 1), pkg(self.cfg["packages"] // 2)
        self.user = pkg(self.cfg["packages"] // 2 + 1)
        self.lang = {"cargo": "rust"}.get(name, name)
        self.root = work / f"{args.scale}-{self.lang}"
        self.cache = work / f"{args.scale}-{name}-cache"
        if name == "iron":
            gen_iron.generate(self.root, self.scale)
            self.files = list(gen_iron.edited_files(self.root, self.scale).values())
        else:
            sys.path.insert(0, str(args.blood_benchmarks / "benches" / "compile-scale"))
            import gen_matrix
            import run_matrix
            self.edits = run_matrix
            made = work / f"{args.scale}-made"
            gen_matrix.generate_scale(args.scale, made, [self.lang])
            shutil.rmtree(self.root, ignore_errors=True)
            shutil.move(made / self.lang, self.root)
            self.files = [run_matrix.edit_file_path(self.root, self.lang, p)
                          for p in (self.last, self.mid, self.user)]
        self.originals = [f.read_text(encoding="utf-8") for f in self.files]

    def rows(self):
        # Go has no check, and no release build of its own.
        return [r for r in ROWS if self.name != "go" or r[3] not in ("check", "build_release")]

    def env(self):
        # (The setting of a wrapper or of flags must not reach the compilers.)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("BLOOD_", "CARGO_", "GO", "RUSTFLAGS", "RUSTC_"))}
        cache = str(self.cache)
        env.update(NO_COLOR="1", LC_ALL="C")
        if self.name == "iron":
            env["IRON_CACHE_DIR"] = cache
        elif self.name == "blood":
            env.update(BLOOD_JOBS=str(JOBS), BLOOD_THREADS=str(JOBS), BLOOD_DAEMON="0", HOME=cache,
                       BLOOD_CACHE_DIR=f"{cache}/cache", BLOOD_OBJ_CACHE=f"{cache}/objects")
        elif self.name == "cargo":
            env.update(CARGO_BUILD_JOBS=str(JOBS), CARGO_NET_OFFLINE="true", CARGO_TARGET_DIR=f"{cache}/target")
            env.update({k: os.environ[k] for k in ("CARGO_HOME", "RUSTUP_HOME") if k in os.environ})
        else:
            env.update(GOMAXPROCS=str(JOBS), GOCACHE=f"{cache}/build", GOPATH=f"{cache}/path",
                       GOFLAGS="-mod=mod", GOTOOLCHAIN="local")
        return env

    def command(self, kind):
        out = str(self.cache / "app")
        if self.name == "iron":
            dev = [] if self.args.default_build else ["--dev"]
            return [str(self.args.iron)] + {
                "check": ["check"], "build_dev": ["build", *dev], "build_release": ["build", "--release"],
                "test_all": ["test", *dev], "test_leaf": ["test", *dev, "leaf_t0"]}[kind]
        if self.name == "blood":
            return [str(self.args.blood), "--db", str(self.cache / "db")] + {
                "check": ["check"], "build_dev": ["build", "--dev", "app.main", "-o", out],
                "build_release": ["build", "--release", "app.main", "-o", out],
                "test_all": ["test"], "test_leaf": ["test", "-k", "leaf_t0"]}[kind]
        if self.name == "cargo":
            verb, *rest = {
                "check": ["check", "--workspace"], "build_dev": ["build", "--bin", "app"],
                "build_release": ["build", "--release", "--bin", "app"], "test_all": ["test", "--workspace"],
                "test_leaf": ["test", "-p", self.last, "--lib", "leaf_t0", "--", "--exact"]}[kind]
            return ["cargo", verb, "--quiet", "--offline"] + rest
        return ["go"] + {
            "build_dev": ["build", "-o", out, "./cmd/app"], "test_all": ["test", "./..."],
            "test_leaf": ["test", f"./{self.last}", "-run", "TestLeaf0"]}[kind]

    def program(self, kind):
        if self.name == "iron":
            return self.root / "target" / "app"
        if self.name == "cargo":
            return self.cache / "target" / ("release" if kind == "build_release" else "debug") / "app"
        return self.cache / "app"

    def forget(self):
        """No caches at all: what a cold row starts with."""
        shutil.rmtree(self.cache, ignore_errors=True)
        self.cache.mkdir(parents=True)
        if self.name == "iron":
            shutil.rmtree(self.root / "target", ignore_errors=True)

    def restore(self):
        for path, text in zip(self.files, self.originals):
            if path.read_text(encoding="utf-8") != text:
                path.write_text(text, encoding="utf-8")

    def edit(self, edit, salt):
        self.restore()
        if edit is None:
            return
        if self.name == "iron":
            gen_iron.apply_edit(self.root, self.scale, edit, salt)
            return
        leaf, mid, _ = self.files
        where = leaf if edit == "body_leaf" else mid
        change = self.edits.apply_body_edit if edit.startswith("body_") else self.edits.apply_sig_edit_def
        where.write_text(change(where.read_text(encoding="utf-8"), self.lang, salt), encoding="utf-8")

    def run(self, kind):
        log = self.cache / "output"
        with open(log, "wb") as out:
            start = time.monotonic()
            child = subprocess.Popen(self.command(kind), cwd=self.root, env=self.env(),
                                     stdin=subprocess.DEVNULL, stdout=out, stderr=out, start_new_session=True)
            stop = threading.Timer(LIMIT_S, os.killpg, (child.pid, signal.SIGKILL))
            stop.start()
            _, status, usage = os.wait4(child.pid, 0)
            stop.cancel()
            wall = time.monotonic() - start
        child.returncode = os.waitstatus_to_exitcode(status)
        # Peak memory is of the largest process, in bytes on macOS and KiB elsewhere.
        unit = 1 if sys.platform == "darwin" else 1024
        return dict(wall_s=round(wall, 4), cpu_s=round(usage.ru_utime + usage.ru_stime, 3),
                    peak_mb=round(usage.ru_maxrss * unit / 1e6, 1), status=child.returncode), \
            log.read_text(errors="replace")

    def wrong(self, row, result, output, checksum):
        """Why this run does not count, or None."""
        _, _, edit, kind, _ = row
        if result["status"] == -signal.SIGKILL:
            return f"stopped after {result['wall_s']:.0f} s"
        if edit == "sig_mid_break":
            if result["status"] == 0:
                return "the changed signature was not reported"
            return None if self.user in output else "the error is not in the package that uses the function"
        if result["status"] != 0:
            return f"exit status {result['status']}: {output[-300:]}"
        if kind == "test_leaf" and self.name in ("iron", "cargo") and "1 passed" not in output:
            return "did not run the one test"
        if checksum:
            printed = subprocess.run([str(self.program(kind))], capture_output=True, text=True).stdout.strip()
            if printed != str(checksum):
                return f"the program prints {printed}, not {checksum}"
        return None


def measure(arm, row, cold_runs, warm_runs, salts):
    name, title, edit, kind, cold = row
    samples, reason, load = [], None, os.getloadavg()[0]
    warm_ups = 0 if cold else 1
    if not cold:
        arm.restore()
        arm.run(kind)              # the state before the edit, checked, built or tested
    for n in range(warm_ups + (cold_runs if cold else warm_runs)):
        if cold:
            arm.forget()
        # The first run has the salt with a published checksum.
        known = EDIT_SALTS.get(edit) if n == 0 else None
        base = BASE_SIG_SALT if edit == "sig_mid_break" else BASE_BODY_SALT
        arm.edit(edit, known or base + 2 * next(salts))
        result, output = arm.run(kind)
        checksum = CHECKSUMS[arm.scale].get(edit or "base") if kind.startswith("build") and (known or not edit) else None
        reason = arm.wrong(row, result, output, checksum)
        if reason:
            break
        if n >= warm_ups:
            samples.append(result)
    arm.restore()
    out = dict(scale=arm.scale, arm=arm.name, row=name, title=title, load_before=round(load, 2),
               command=" ".join([Path(arm.command(kind)[0]).name] + arm.command(kind)[1:]), samples=samples)
    if reason:
        return dict(out, wrong=reason)
    return dict(out, **{k: statistics.median(s[k] for s in samples) for k in ("wall_s", "cpu_s", "peak_mb")})


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--scale", choices=SCALES, required=True)
    ap.add_argument("--arms", default="iron", help="comma separated: iron, blood, cargo, go")
    ap.add_argument("--rows", help="comma separated names of rows (default: all nine)")
    ap.add_argument("--iron", type=lambda p: Path(p).resolve(), default=shutil.which("iron"))
    ap.add_argument("--default-build", action="store_true",
                    help="build and test Iron without --dev, so with the C optimized")
    ap.add_argument("--blood", type=lambda p: Path(p).resolve(), default=shutil.which("blood"))
    ap.add_argument("--blood-benchmarks", type=lambda p: Path(p).resolve())
    ap.add_argument("--work", type=lambda p: Path(p).resolve(), required=True)
    ap.add_argument("--cold", type=int, default=2)
    ap.add_argument("--warm", type=int, default=3)
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()
    arms = args.arms.split(",")
    if set(arms) - {"iron"} and not args.blood_benchmarks:
        ap.error("the other arms need --blood-benchmarks")
    args.work.mkdir(parents=True, exist_ok=True)
    print(f"{args.scale}, {platform.system()} {platform.machine()}, {os.cpu_count()} processors, {JOBS} jobs")
    results, salts = [], iter(range(1000, 1 << 20))
    for name in arms:
        arm = Arm(name, args, args.work)
        arm.forget()
        for row in arm.rows():
            if args.rows and row[0] not in args.rows.split(","):
                continue
            r = measure(arm, row, args.cold, args.warm, salts)
            results.append(r)
            print(f"{name:6} {r['row']:20} " + (f"WRONG: {r['wrong']}" if "wrong" in r else
                  f"{r['wall_s']:9.3f} s  {r['cpu_s']:9.2f} s CPU  {r['peak_mb']:8.0f} MB  load {r['load_before']}"),
                  flush=True)
            if args.out:
                args.out.write_text(json.dumps(results, indent=1) + "\n")
    return any("wrong" in r for r in results)


if __name__ == "__main__":
    sys.exit(main())
