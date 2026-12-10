#!/usr/bin/env python3
"""Failing runs for borrow-check rejections (#1125, #1156).

1. Every trap of tests/compile_fail/borrow is checked with
   `ironc check --emit-witness --format=json`: each borrow-check error has a
   `witness` that is either confirmed, with the run-time check that stopped
   the program and where the run started (`via`: `main`, a test, a harness
   that calls the function), or none, with the reason and the note that
   the rejection may be conservative. A run confirms one error at most.
   The share of traps with a confirmed witness is printed; it may not fall
   below the count recorded in tests/integration/borrow_witness/confirmed.txt
   (`--update` rewrites it).
2. Every runnable witness in tests/compile_fail/borrow/witness/ still stops
   with the message of its `@expect-panic:` marker, and its trap exists.
3. `--emit-witness=DIR` stores a confirmed trap, its .expected and the
   runnable sibling, and the stored sibling stops as its marker says.

Usage: borrow_witness.py <ironc> <tests dir> [--update]
"""
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile


def check(ironc, path, extra=()):
    p = subprocess.run([ironc, "check", "--emit-witness", "--format=json", *extra,
                        os.path.basename(path)], cwd=os.path.dirname(path),
                       capture_output=True, text=True, timeout=600)
    return json.loads(p.stdout)


def run_stops(ironc, path):
    with open(path) as f:
        m = re.search(r"@expect-panic:\s*(.+)", f.read())
    if not m:
        return f"{path}: no @expect-panic marker"
    p = subprocess.run([ironc, "run", os.path.basename(path)], cwd=os.path.dirname(path),
                       capture_output=True, text=True, timeout=300)
    if p.returncode == 0 or m.group(1).strip() not in p.stderr:
        return f"{path}: did not stop with `{m.group(1).strip()}` (exit {p.returncode})"
    return None


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    ironc, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    update = "--update" in sys.argv[3:]
    traps_dir = os.path.join(tests, "compile_fail", "borrow")
    traps = sorted(os.path.join(traps_dir, n) for n in os.listdir(traps_dir) if n.endswith(".iron"))
    bad = []

    # 1. every trap
    def one(path):
        out = check(ironc, path)
        errors = [d for d in out["diagnostics"] if d.get("rule") and d["severity"] == "error"]
        confirmed = []
        for d in errors:
            w = d.get("witness")
            if not w or w["status"] not in ("confirmed", "none"):
                return path, None, f"{path}: no witness on {d['code']}"
            if w["status"] == "confirmed":
                if not w["panic"].startswith("iron: ") or d["rule"] not in w["rule"].split("/"):
                    return path, None, f"{path}: a confirmed witness that does not match: {w}"
                confirmed.append(w.get("via"))
            elif "conservative" not in w["note"] or "noborrow" not in w["note"]:
                return path, None, f"{path}: no conservative note: {w}"
        if len(confirmed) != len(set(confirmed)):
            return path, None, f"{path}: one run confirmed more than one error: {confirmed}"
        return path, bool(errors) and bool(confirmed), None

    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        results = list(pool.map(one, traps))
    rule_traps = 0
    confirmed = []
    for path, ok, err in results:
        if err:
            bad.append(err)
        elif ok is not None:
            rule_traps += 1
            if ok:
                confirmed.append(os.path.basename(path))
    print(f"traps: {len(traps)}, with a confirmed witness: {len(confirmed)} "
          f"({100 * len(confirmed) // max(1, len(traps))}%)")
    record = os.path.join(tests, "integration", "borrow_witness", "confirmed.txt")
    if update:
        os.makedirs(os.path.dirname(record), exist_ok=True)
        with open(record, "w") as f:
            f.write("".join(n + "\n" for n in confirmed))
    else:
        with open(record) as f:
            want = [l.strip() for l in f if l.strip()]
        lost = sorted(set(want) - set(confirmed))
        if lost:
            bad.append("no longer confirmed: " + ", ".join(lost))

    # 2. the stored runnable witnesses
    wdir = os.path.join(traps_dir, "witness")
    for name in sorted(os.listdir(wdir)) if os.path.isdir(wdir) else []:
        if not name.endswith(".iron"):
            continue
        if not os.path.exists(os.path.join(traps_dir, name)):
            bad.append(f"witness/{name}: no trap {name} beside it")
        err = run_stops(ironc, os.path.join(wdir, name))
        if err:
            bad.append(err)

    # 3. storing
    if confirmed:
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "src")
            os.makedirs(src)
            shutil.copy(os.path.join(traps_dir, confirmed[0]), src)
            store = os.path.join(tmp, "store")
            out = check(ironc, os.path.join(src, confirmed[0]), [f"--emit-witness={store}"])
            stem = confirmed[0][:-5]
            fx = [d["witness"].get("fixture") for d in out["diagnostics"] if d.get("witness")]
            for f in (f"{stem}.iron", f"{stem}.expected", f"witness/{stem}.iron"):
                if not os.path.exists(os.path.join(store, f)):
                    bad.append(f"--emit-witness=DIR did not store {f}")
            if os.path.join(store, f"{stem}.iron") not in fx:
                bad.append(f"the fixture is not named in the JSON: {fx}")
            err = run_stops(ironc, os.path.join(store, "witness", f"{stem}.iron"))
            if err:
                bad.append(err)

    for b in bad:
        print("FAIL:", b)
    if bad:
        sys.exit(1)
    print("borrow_witness OK")


if __name__ == "__main__":
    main()
