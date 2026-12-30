#!/usr/bin/env python3
"""Measures the suites of suites.py and writes a receipt for each. See METHOD.md.

usage: capture.py [--suite NAME]... [--only TEXT] [--runs 10] [--warmup 3]
                  [--out DIR] [--publishable] [--pin CPU] [--wait SECONDS]

Without --out it only prints the tables, and then programs that were not built
are left out. With --out every program has to be there, and the receipt goes to
DIR/<iron version>/<suite>.<system>-<architecture>.json. A receipt that is
publishable is never written over.

--publishable starts only on a quiet machine: it waits up to --wait seconds
before each workload for the load to fall, refuses to start on battery or, on
Linux, without --pin, and writes no receipt that fails a gate.
"""
import argparse
import contextlib
import datetime
import fcntl
import getpass
import hashlib
import json
import os
import platform
import re
import resource
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

import gates
import stats
import suites
import threads

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.abspath(os.environ.get("BLOOD_BENCH_DIR", os.path.expanduser("~/.cache/iron-blood-bench")))
MAC = sys.platform == "darwin"
SYSTEM = "macOS" if MAC else "Linux"
ENVIRONMENT = {**os.environ, "LC_ALL": "C", "TZ": "UTC"}


def fail(message):
    sys.exit(f"capture.py: {message}")


def text_of(*argv):
    return subprocess.run(argv, capture_output=True, text=True, check=True, env=ENVIRONMENT, cwd=WORK).stdout.strip()


def read(path):
    with open(path) as f:
        return f.read()


# --- the machine ---------------------------------------------------------

def machine():
    """What the numbers depend on, and nothing that names the machine or its user."""
    if MAC:
        cpu, memory = text_of("sysctl", "-n", "machdep.cpu.brand_string"), int(text_of("sysctl", "-n", "hw.memsize"))
        version = platform.mac_ver()[0]
    else:
        cpu = re.search(r"model name\s*: (.*)", read("/proc/cpuinfo"))[1]
        memory = int(re.search(r"MemTotal:\s*(\d+)", read("/proc/meminfo"))[1]) * 1024
        release = dict(re.findall(r'^(\w+)="?([^"\n]*)', read("/etc/os-release"), re.M))
        version = f"{release.get('PRETTY_NAME', '')}, kernel {platform.release().split('-')[0]}"
    return {"cpu": cpu, "architecture": platform.machine().replace("aarch64", "arm64"), "system": SYSTEM,
            "system_version": version, "processors": os.cpu_count(), "memory_bytes": memory}


def host_busy_ns():
    if MAC:
        return int(text_of("bin/sampler_macos", "--host-busy"))
    ticks = [int(v) for v in read("/proc/stat").split("\n", 1)[0].split()[1:]]
    return (sum(ticks[:3]) + sum(ticks[5:8])) * 10**9 // os.sysconf("SC_CLK_TCK")


def children_ns():
    used = resource.getrusage(resource.RUSAGE_CHILDREN)
    return int((used.ru_utime + used.ru_stime) * 1e9)


def mains_power():
    return "AC Power" in text_of("pmset", "-g", "batt") if MAC else None


def wait_until_quiet(seconds):
    until = time.monotonic() + seconds
    while os.getloadavg()[0] > gates.MAX_LOAD and time.monotonic() < until:
        time.sleep(5)


@contextlib.contextmanager
def session_lock():
    with open(os.path.join(tempfile.gettempdir(), "iron-bench.lock"), "w") as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            fail("another capture is running")
        yield


# --- the programs --------------------------------------------------------

def stripped_size(path):
    with tempfile.TemporaryDirectory() as d:
        copy = shutil.copy(os.path.realpath(path), os.path.join(d, "program"))
        os.chmod(copy, 0o755)
        subprocess.run(["strip", copy], check=True, capture_output=True)
        return os.path.getsize(copy)


def digest(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while block := f.read(1 << 20):
            h.update(block)
    return h.hexdigest()


def describe(program, build):
    versions = build["versions"]
    path = os.path.join(WORK, program["binary"])
    prebuilt = program["flags"] == "prebuilt"
    library = program["name"].split(",")[0].split()[0]
    by_iron = program["flags"].startswith("ironc ")
    if by_iron:
        version, compiler = versions["iron"], versions["iron"]
    elif program["language"] == "Blood":
        version, compiler = versions["blood"], versions["blood"]
    else:
        built_by = versions["rust" if program["language"] == "Rust" else "c"]
        version, compiler = versions[library], None if prebuilt else built_by
    cpu = build["iron_cpu"] if by_iron else build["cpu"]
    return {**program, "version": version, "compiler": compiler,
            "flags": program["flags"].format(cpu=cpu, march=build["march"]),
            "cpu_target": None if prebuilt else cpu, "stripped_bytes": stripped_size(path), "sha256": digest(path)}


# --- running -------------------------------------------------------------

def first_run(argv):
    """One run before anything is timed: the digest of the output, and the size a compressor reports."""
    p = subprocess.run(argv, capture_output=True, env=ENVIRONMENT, cwd=WORK)
    if p.returncode:
        fail(f"{shlex.join(argv)} ended with {p.returncode}: {p.stderr.decode(errors='replace')[-500:]}")
    size = re.search(rb"\bout=(\d+)", p.stderr)
    return {"sha256": hashlib.sha256(p.stdout).hexdigest(), "stdout_bytes": len(p.stdout), "coded_bytes": int(size[1]) if size else None}


def rounds(names, warmup, runs):
    """A B B A: every second round runs the programs in the opposite order."""
    for r in range(warmup + runs):
        yield r - warmup, names if r % 2 == 0 else names[::-1]


FIELDS = ("wall_ns", "user_ns", "sys_ns", "peak_rss_bytes", "instructions", "cycles")


def run_with_sampler(commands, sums, warmup, runs):
    samples = {p: {f: [] for f in (*FIELDS, "performance_core_share")} for p in commands}
    for r, order in rounds(list(commands), warmup, runs):
        for p in order:
            got = json.loads(text_of("bin/sampler_macos", *commands[p]))
            if got["exit_code"] or got["stdout_sha256"] != sums[p]["sha256"]:
                fail(f"{p}: a run gave another output or ended with {got['exit_code']}")
            if r >= 0:
                for f in FIELDS:
                    samples[p][f].append(got[f])
                samples[p]["performance_core_share"].append(round(got["performance_core_cycles"] / max(got["cycles"], 1), 4))
    return samples


def run_with_bbench(commands, warmup, runs, pin, load_limit):
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "bbench.json")
        argv = ["bin/bbench", "--hw", "--lock", "--order", "abba", "--runs", str(runs), "--warmup", str(warmup), "--verify", "--output", "pipe", "--json", out]
        argv += ["--pin", str(pin)] if pin is not None else []
        argv += ["--max-load", str(load_limit)] if load_limit else []
        for p, command in commands.items():
            argv += ["-n", p, shlex.join(command)]
        done = subprocess.run(argv, capture_output=True, text=True, env=ENVIRONMENT, cwd=WORK)
        if done.returncode:
            fail(f"bbench ended with {done.returncode}: {done.stderr[-800:]}")
        doc = json.loads(read(out))
    if doc["schema"] != "bbench.v1" or doc["config"]["order"].upper() != "ABBA" or not doc["parity_ok"]:
        fail("bbench did not do what was asked of it")
    samples = {}
    for row in doc["results"]:
        ordered = sorted(row["samples"], key=lambda s: s["round"])
        value = lambda s, f: (s.get("hw") or {}).get(f) if f in ("instructions", "cycles") else s[f]
        columns = {f: [value(s, f) for s in ordered] for f in FIELDS}
        samples[row["name"]] = {f: None if None in c else c for f, c in columns.items()}
    return samples


def measure_threads(work, programs, options):
    """A workload of a suite with threads: the table's figures, no receipt."""
    commands = {p: argv for p, argv in work["commands"].items() if p in programs}
    missing = [f for f in work["inputs"] if not os.path.exists(os.path.join(WORK, f))]
    if missing:
        print(f"\n{work['title']}: left out, there is no {', '.join(missing)} (build.sh)")
        return
    load, agreed = os.getloadavg()[0], None
    samples = {p: {f: [] for f in threads.FIELDS} for p in commands}
    for r, order in rounds(list(commands), options.warmup, options.runs):
        for p in order:
            try:
                for f in work["inputs"]:        # in the page cache, whoever ran before
                    digest(os.path.join(WORK, f))
                same, sample = threads.run(commands[p], ENVIRONMENT, WORK, work.get("threads", threads.THREADS), work.get("answer", False))
            except (OSError, RuntimeError, ValueError) as e:
                fail(f"{work['id']}, {p}: {e}")
            agreed = agreed or same
            if same != agreed:
                fail(f"{work['id']}: {p} did other work: {same}, not {agreed}")
            if r >= 0:
                for f in threads.FIELDS:
                    samples[p][f].append(sample[f])
    results = {p: {"hot_path": suites.hot_path(programs[p], work["id"]), "samples": s, **stats.summary(s)} for p, s in samples.items()}
    for r in results.values():
        r["tier"] = "unchecked" if r["hot_path"]["written_in"] in ("C", suites.RUNTIME_C) else "idiomatic-safe"
    print(f"\n{work['title']} (load {load:.2f} before, {os.getloadavg()[0]:.2f} after)\n")
    print("| Program | Median ms | 95 % interval | M instructions | M cycles | p99 us | Written in | Iron is |\n|---|---:|---:|---:|---:|---:|---|---:|")
    ratios = {c["against"]: f"{c['ratio']:.2f}x, {c['verdict']}" for c in stats.comparisons({p: programs[p]["role"] for p in results}, results)
              if programs[c["of"]]["role"] == "iron"}
    for p, r in results.items():
        low, high = r["wall_ns_ci95"]
        print(f"| {programs[p]['name']} | {r['wall_ns_median'] / 1e6:.2f} | {low / 1e6:.2f} to {high / 1e6:.2f} | {r['instructions_median'] / 1e6:.1f} "
              f"| {r['cycles_median'] / 1e6:.1f} | {r['p99_ns_median'] / 1e3:.1f} | {r['hot_path']['written_in']} | {ratios.get(p, '')} |", flush=True)


def measure(work, programs, options):
    commands = {p: argv for p, argv in work["commands"].items() if p in programs}
    if options.publishable:
        wait_until_quiet(options.wait)
    load, busy, mine, start = os.getloadavg()[0], host_busy_ns(), children_ns(), time.monotonic_ns()
    if options.publishable and load > gates.MAX_LOAD:
        fail(f"the load is {load:.2f} before {work['id']}, above {gates.MAX_LOAD}: run this when the machine is quiet")
    sums = {p: first_run(argv) for p, argv in commands.items()}
    if len({s["sha256"] for s in sums.values()}) != 1:
        fail(f"{work['id']}: the programs print different bytes: { {p: s['sha256'][:12] for p, s in sums.items()} }")
    if MAC:
        samples = run_with_sampler(commands, sums, options.warmup, options.runs)
    else:
        # The benchmark itself is one unit of the load while it runs.
        samples = run_with_bbench(commands, options.warmup, options.runs, options.pin, 1 + gates.MAX_LOAD if options.publishable else None)
    other = (host_busy_ns() - busy - (children_ns() - mine)) / (time.monotonic_ns() - start)
    one = next(iter(sums.values()))
    paths = {p: suites.hot_path(programs[p], work["id"]) for p in samples}
    results = {p: {"command": shlex.join(commands[p]), "hot_path": paths[p], "tier": suites.tier(programs[p]["role"], paths[p]["written_in"]), "coded_bytes": sums[p]["coded_bytes"], "samples": s, **stats.summary(s)}
               for p, s in samples.items()}
    return {"id": work["id"], "title": work["title"], "repeat": work["repeat"],
            "inputs": [{"name": os.path.basename(f), "bytes": os.path.getsize(os.path.join(WORK, f)), "sha256": digest(os.path.join(WORK, f))} for f in work["inputs"]],
            "caveats": work["caveats"], "load_before": round(load, 2), "other_cpu": round(max(other, 0), 2),
            "parity": {"ok": True, "sha256": one["sha256"], "stdout_bytes": one["stdout_bytes"]},
            "results": results, "comparisons": stats.comparisons({p: programs[p]["role"] for p in results}, results)}


# --- output --------------------------------------------------------------

def table(work, programs):
    print(f"\n{work['title']} (load {work['load_before']}, other work on {work['other_cpu']} processors)\n")
    print("| Program | Median ms | 95 % interval | M instructions | M cycles | Peak MB | Written in | Iron is |\n|---|---:|---:|---:|---:|---:|---|---:|")
    ratios = {c["against"]: f"{c['ratio']:.2f}x, {c['verdict']}" for c in work["comparisons"] if programs[c["of"]]["role"] == "iron"}
    for p, r in work["results"].items():
        low, high = r["wall_ns_ci95"]
        count = lambda f: f"{r[f] / 1e6:.1f}" if r.get(f) else "-"
        print(f"| {programs[p]['name']} | {r['wall_ns_median'] / 1e6:.2f} | {low / 1e6:.2f} to {high / 1e6:.2f} | {count('instructions_median')} "
              f"| {count('cycles_median')} | {r['peak_rss_bytes_median'] / 1e6:.1f} | {r['hot_path']['written_in']} | {ratios.get(p, '')} |", flush=True)


def refuse_names(text):
    """The repository is public: a receipt says what the machine is, not whose."""
    for word in (getpass.getuser(), platform.node(), platform.node().split(".")[0], os.path.expanduser("~"), WORK):
        if len(word) > 2 and word.lower() in text.lower():
            fail("the receipt would name the machine, its user or a path of it")


def write(receipt, out):
    m = receipt["machine"]
    folder = os.path.join(out, receipt["iron_version"])
    path = os.path.join(folder, f"{receipt['suite']}.{m['system'].lower()}-{m['architecture']}.json")
    if os.path.exists(path) and json.loads(read(path))["measurement_tier"] == "publishable":
        fail(f"{path} is publishable and stays as it is")
    text = json.dumps(receipt, indent=1) + "\n"
    # One line for each list of samples keeps the file readable.
    text = re.sub(r"\[\n\s+([-\d.,\s]+?)\n\s+\]", lambda found: "[" + re.sub(r"\s+", " ", found[1]) + "]", text)
    refuse_names(text)
    os.makedirs(folder, exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    print(f"\n{receipt['measurement_tier']}: {path}")
    for g in receipt["gates"]:
        if not g["ok"]:
            print(f"  not met: {g['name']}: {g['observed']} (required: {g['required']})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", action="append", choices=sorted(suites.SUITES))
    ap.add_argument("--only", default="")
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--warmup", type=int, default=3)
    ap.add_argument("--out")
    ap.add_argument("--publishable", action="store_true")
    ap.add_argument("--pin", type=int)
    ap.add_argument("--wait", type=int, default=300)
    options = ap.parse_args()
    if options.only and options.out:
        fail("a receipt holds a whole suite: --only and --out do not go together")
    if options.publishable and not (options.out and options.runs >= gates.MIN_RUNS and options.warmup >= 1):
        fail(f"--publishable needs --out, a warm-up and at least {gates.MIN_RUNS} runs")
    if MAC and options.pin is not None:
        fail("macOS has no way to pin a process to a processor")
    if options.publishable and (MAC and not mains_power() or not MAC and options.pin is None):
        fail("--publishable needs mains power" if MAC else "--publishable needs --pin")
    build = json.loads(read(os.path.join(WORK, "build.json")))
    with session_lock():
        for name in options.suite or suites.SUITES:
            suite = suites.SUITES[name]
            built = {p: d for p, d in suite["programs"].items() if os.path.exists(os.path.join(WORK, d["binary"]))}
            missing = sorted(set(suite["programs"]) - set(built))
            if options.out and missing and not suite.get("threads"):
                fail(f"{name}: not built: {', '.join(missing)}")
            chosen = [w for w in suite["workloads"] if options.only in f"{name} {w['id']} {w['title']}"]
            if not chosen:
                continue
            if suite.get("threads"):
                if MAC or options.out:
                    if options.suite:
                        fail(f"{name}: this suite is measured on Linux, and has no receipt yet (METHOD.md)")
                    continue
                print(f"\n## {suite['title']}")
                for work in chosen:
                    measure_threads(work, built, options)
                continue
            print(f"\n## {suite['title']}")
            done = []
            for work in chosen:
                done.append(measure(work, built, options))
                table(done[-1], built)
            if not options.out:
                continue
            session = {"runner": build["versions"]["bbench"] if not MAC else "sampler_macos",
                       "order": "ABBA", "runs": options.runs, "warmup": options.warmup, "locked": True, "pinned_cpu": options.pin,
                       "mains_power": mains_power(), "counters": "user and kernel mode" if MAC else "user mode"}
            found = gates.gates(SYSTEM, session, done)
            if options.publishable and gates.tier(found) != "publishable":
                fail(f"{name}: no receipt, a gate does not hold: {[g for g in found if not g['ok']]}")
            write({"schema": "iron-bench.receipt.v1", "suite": name, "title": suite["title"], "iron_version": build["iron_version"],
                   "captured_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
                   "measurement_tier": gates.tier(found), "gates": found, "machine": machine(), "session": session,
                   "programs": {p: describe(d, build) for p, d in built.items()}, "workloads": done}, options.out)


if __name__ == "__main__":
    main()
