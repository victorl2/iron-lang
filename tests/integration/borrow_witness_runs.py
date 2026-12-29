#!/usr/bin/env python3
"""Where a witness run starts (#1156), on every platform Iron builds on.

1. A package (`iron check --emit-witness` packs it into one source): a
   rejection in a function `main` calls is confirmed by the run from
   `main`; one in a function only a test calls, by that test; one in a
   function nothing calls, by a harness that calls it.
2. A single file: the same for a function `main` does not call, and a
   function that takes what the harness cannot build has no witness, with
   the reason "not reachable".
3. `--emit-witness=DIR` stores a harness run: the runnable sibling calls
   the function and stops as its marker says.
4. A build or a run killed at its time limit (IRON_WITNESS_BUILD_SECONDS,
   IRON_WITNESS_RUN_SECONDS set to 0) is no witness, says so in the reason
   and has `timed_out` (#1380): a loaded machine is not a lost confirmation.

Usage: borrow_witness_runs.py <iron> <ironc>
"""
import os
import re
import subprocess
import sys
import tempfile

import diag_json

B2 = """//iron:borrow
pub func {name}(done: Bool) {{
    val buf = heap Buffer(99)
    if done {{
        free buf
    }}
    println("{{buf.id}}")
    leak buf
}}
"""

BUFFERS = ("object Buffer {\n    val id: Int\n}\n\n" + B2.format(name="shown") + "\n" +
           B2.format(name="tested") + "\n" + B2.format(name="unused") + "\n" +
           'test "tested frees" {\n    tested(true)\n}\n')

MAIN = "func main() {\n    shown(true)\n}\n"

SINGLE = ("object Buffer {\n    val id: Int\n}\n\n" + B2.format(name="unused") + "\n" +
          "object Opaque {\n    val f: func() -> Int\n}\n\n" +
          "//iron:borrow\npub func opaque(o: Opaque, done: Bool) {\n"
          "    val buf = heap Buffer(99)\n    if done {\n        free buf\n    }\n"
          "    println(\"{buf.id}\")\n    leak buf\n}\n\n"
          "func main() {}\n")


def witnesses(out):
    got = {}
    for d in out["diagnostics"]:
        w = d.get("witness")
        if w:
            got[d.get("function") or d["message"]] = w
    return got


def direct_run(ironc, single):
    """What the harness run printed, built and run by hand: for a failure."""
    prog = os.path.join(single, "direct.iron")
    with open(prog, "w") as f:
        f.write(SINGLE.replace("//iron:borrow", "").replace("func main() {}",
                "func main() {\n    unused(true)\n}"))
    exe = os.path.join(single, "direct" + (".exe" if os.name == "nt" else ""))
    b = subprocess.run([ironc, "build", "--borrow-audit", "--no-borrow-check", prog, "-o", exe],
                       cwd=single, capture_output=True, text=True, timeout=300)
    if b.returncode != 0:
        return f"the harness by hand does not build: {b.stdout[-600:]} {b.stderr[-600:]}"
    env = dict(os.environ, IRON_PANIC_FORMAT="json")
    r = subprocess.run([exe], cwd=single, capture_output=True, text=True, timeout=60, env=env)
    return f"the harness by hand: exit {r.returncode}, stderr: {r.stderr[-1200:]}"


def run(cmd, cwd, env=None):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=900,
                       env=dict(os.environ, **env) if env else None)
    try:
        return diag_json.parse(p.stdout), p
    except ValueError:
        return None, p


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    iron, ironc = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        # 1. a package
        pkg = os.path.join(tmp, "pkg")
        os.makedirs(os.path.join(pkg, "src"))
        with open(os.path.join(pkg, "iron.toml"), "w") as f:
            f.write('[package]\nname = "witness_pkg"\nversion = "0.1.0"\ntype = "bin"\n')
        with open(os.path.join(pkg, "src", "main.iron"), "w") as f:
            f.write(MAIN)
        with open(os.path.join(pkg, "src", "buffers.iron"), "w") as f:
            f.write(BUFFERS)
        out, p = run([iron, "check", "--emit-witness", "--format=json"], pkg)
        if out is None:
            bad.append(f"package: no JSON (exit {p.returncode}): {p.stdout[-800:]} {p.stderr[-800:]}")
        else:
            got = witnesses(out)
            want = {"shown": "main", "tested": 'test "tested frees"',
                    "unused": "a harness that calls `unused`"}
            for fn, via in want.items():
                w = got.get(fn)
                if not w or w["status"] != "confirmed" or w.get("via") != via:
                    bad.append(f"package: `{fn}` is not confirmed from {via}: {w}")
                elif w["function"] != fn or "B2" not in w["rule"].split("/"):
                    bad.append(f"package: `{fn}` confirmed by another check: {w}")

        # 2. a single file
        single = os.path.join(tmp, "single")
        os.makedirs(single)
        with open(os.path.join(single, "harness.iron"), "w") as f:
            f.write(SINGLE)
        out, p = run([ironc, "check", "--emit-witness", "--format=json", "harness.iron"], single)
        if out is None:
            bad.append(f"single file: no JSON (exit {p.returncode}): {p.stderr[-800:]}")
        else:
            got = witnesses(out)
            w = got.get("unused")
            if not w or w["status"] != "confirmed" or w.get("via") != "a harness that calls `unused`":
                bad.append(f"single file: `unused` is not confirmed by the harness: {w}")
                bad.append(direct_run(ironc, single))
            w = got.get("opaque")
            if not w or w["status"] != "none" or not w["reason"].startswith("not reachable"):
                bad.append(f"single file: `opaque` has a witness or another reason: {w}")

        # 3. storing a harness run
        store = os.path.join(tmp, "store")
        out, p = run([ironc, "check", "--emit-witness=" + store, "--format=json", "harness.iron"],
                     single)
        sibling = os.path.join(store, "witness", "harness.iron")
        if not os.path.exists(sibling):
            bad.append("--emit-witness=DIR did not store the harness run")
        else:
            with open(sibling) as f:
                text = f.read()
            m = re.search(r"@expect-panic:\s*(.+)", text)
            if not m or "unused(true)" not in text:
                bad.append(f"the stored run does not call `unused`: {text[-300:]}")
            else:
                r = subprocess.run([ironc, "run", "--borrow-check=off", "harness.iron"], cwd=os.path.dirname(sibling),
                                   capture_output=True, text=True, timeout=300)
                if r.returncode == 0 or m.group(1).strip() not in r.stderr:
                    bad.append(f"the stored run did not stop with `{m.group(1).strip()}`: "
                               f"{r.stderr[-400:]}")

        # 4. the time limit
        for limit, what in (("IRON_WITNESS_BUILD_SECONDS", "the build"),
                            ("IRON_WITNESS_RUN_SECONDS", "the run")):
            out, p = run([ironc, "check", "--emit-witness", "--format=json", "harness.iron"],
                         single, {limit: "0"})
            if out is None:
                bad.append(f"{limit}=0: no JSON (exit {p.returncode}): {p.stderr[-800:]}")
                continue
            w = witnesses(out).get("unused")
            if (not w or w["status"] != "none" or w.get("timed_out") is not True or
                    "time limit" not in w["reason"] or not w["reason"].startswith(what)):
                bad.append(f"{limit}=0: `unused` is not a witness that timed out: {w}")

    for b in bad:
        print("FAIL:", b)
    if bad:
        sys.exit(1)
    print("borrow_witness_runs OK")


if __name__ == "__main__":
    main()
