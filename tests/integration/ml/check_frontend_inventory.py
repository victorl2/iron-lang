#!/usr/bin/env python3
"""check_frontend_inventory.py -- src/ml/frontend_inventory.tsv is true (#1100).

    check_frontend_inventory.py SRC_DIR [--headers INCLUDE_DIR]

Checks every row:
  - the status is one of the known ones; `verified` and `implemented` rows
    name Iron declarations, other rows name none;
  - every Iron name is declared in the ml standard library (`Type`,
    `Type.member`, or a bare `member` of the type named before it);
  - a `verified` row's evidence is a ctest the build declares followed by
    programs under tests/integration/ml, and each Iron name is used by one
    of those programs;
  - `repro` is empty or `repro`.
  - `cuda` is empty unless the row is `verified`, and then says where the
    row runs on a CUDA device: `test_ml_frontend_gpu` (one of its evidence
    programs is under frontend/, takes a device and so runs against its
    native twin on cuda:0), `test_ml_gpu` (a program of the GPU pass of
    run_ml_tests.sh uses one of its Iron names), `host` or `none`.
With --headers (the backend package's libtorch/include), also: the
nn.module rows are exactly torch::nn::Module and the modules the headers
declare (TORCH_MODULE and ModuleHolder classes), and the optim rows list
every optimizer and scheduler class they declare.

Prints a summary by status and the `repro` rows not verified, then
"frontend_inventory OK" or the problems.
"""
import os
import re
import sys

STATUSES = ("verified", "implemented", "missing", "operators", "unavailable", "outside")
BOUND = ("verified", "implemented")
COLUMNS = ["surface", "upstream", "iron", "status", "evidence", "repro", "notes", "cuda"]
CUDA = ("test_ml_frontend_gpu", "test_ml_gpu", "host", "none")


def stdlib_names(src):
    """Types and Type.member names declared by src/stdlib/ml*.iron."""
    names = set()
    d = os.path.join(src, "src", "stdlib")
    head = re.compile(r"^(?:\w+ )*(?:object|interface|enum) (\w+)")
    member = re.compile(r"^\s+(?:(?:static|readonly|threadsafe|pub) )*(?:func (\w+)\(|(?:val|var) (\w+):)")
    variant = re.compile(r"^\s+([A-Z]\w*),?\s*$")
    for f in sorted(os.listdir(d)):
        if not (f.startswith("ml") and f.endswith(".iron")):
            continue
        cur = None
        for line in open(os.path.join(d, f), encoding="utf-8"):
            m = head.match(line)
            if m:
                cur = m.group(1)
                names.add(cur)
                continue
            if line.startswith("}"):
                cur = None
                continue
            if cur is None:
                continue
            m = member.match(line)
            if m:
                names.add(cur + "." + (m.group(1) or m.group(2)))
                continue
            m = variant.match(line)
            if m:
                names.add(cur + "." + m.group(1))
    return names


def iron_names(field):
    """`A.b, c, D` -> ["A.b", "A.c", "D"]."""
    out = []
    owner = None
    for part in (p.strip() for p in field.split(",")):
        if not part:
            continue
        if part[0].isupper():
            owner = part.split(".")[0]
            out.append(part)
        elif owner:
            out.append(owner + "." + part)
        else:
            out.append(part)
    return out


def declared_tests(src):
    files = [os.path.join(src, "CMakeLists.txt")]
    # (and the tests registered next to their sources: cmake/TestFiles.cmake)
    for root, _, names in os.walk(os.path.join(src, "tests")):
        files += [os.path.join(root, f) for f in names if f.endswith(".test.cmake")]
    return {t for f in files for t in re.findall(r"add_test\(NAME (\w+)", open(f, encoding="utf-8").read())}


def header_lists(inc):
    api = os.path.join(inc, "torch", "csrc", "api", "include", "torch")
    modules, optim = {"Module"}, set()
    for root, _, files in os.walk(os.path.join(api, "nn", "modules")):
        for f in files:
            text = open(os.path.join(root, f), encoding="utf-8").read()
            modules.update(re.findall(r"^TORCH_MODULE\((\w+)\)", text, re.M))
            modules.update(re.findall(r"^class (?:TORCH_API )?(\w+) : public torch::nn::ModuleHolder<", text, re.M))
    for root, _, files in os.walk(os.path.join(api, "optim")):
        for f in files:
            text = open(os.path.join(root, f), encoding="utf-8").read()
            optim.update(re.findall(r"^class TORCH_API (\w+) : public (?:Optimizer|LRScheduler)\b", text, re.M))
            optim.update(re.findall(r"^class TORCH_API (\w+Scheduler) \{", text, re.M))
    return modules, optim


_gpu_pass = None


def gpu_pass_sources(ml, problems):
    """The text of every program the GPU pass of run_ml_tests.sh builds."""
    global _gpu_pass
    if _gpu_pass is None:
        script = open(os.path.join(ml, "run_ml_tests.sh"), encoding="utf-8").read()
        branch = script[script.index("\n--gpu)"):]
        build = r'build "?[\w$]+"? "\$HERE/([\w/]+)\.iron"'
        progs = set(re.findall(build, branch))
        # The functions the pass calls build their own programs (under a
        # name they are given, for a program run against two packages).
        for func, body in re.findall(r"^(\w+)\(\) \{\n(.*?)^\}", script, re.M | re.S):
            if re.search(r"^\s+(?:if )?" + func + r"\b", branch, re.M):
                progs.update(re.findall(build, body))
        if not progs:
            problems.append("run_ml_tests.sh: no program found in the --gpu pass")
        _gpu_pass = "".join(open(os.path.join(ml, p + ".iron"), encoding="utf-8").read() for p in sorted(progs))
    return _gpu_pass


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    src = sys.argv[1]
    inc = None
    if len(sys.argv) >= 4 and sys.argv[2] == "--headers":
        inc = sys.argv[3]
    path = os.path.join(src, "src", "ml", "frontend_inventory.tsv")
    names = stdlib_names(src)
    tests = declared_tests(src)
    ml = os.path.join(src, "tests", "integration", "ml")
    problems = []
    rows = []
    header_seen = False
    for n, line in enumerate(open(path, encoding="utf-8"), 1):
        line = line.rstrip("\n")
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if not header_seen:
            if cols != COLUMNS:
                problems.append(f"line {n}: the header is not {' '.join(COLUMNS)}")
            header_seen = True
            continue
        if len(cols) != len(COLUMNS):
            problems.append(f"line {n}: {len(cols)} columns, not {len(COLUMNS)}")
            continue
        row = dict(zip(COLUMNS, cols))
        row["line"] = n
        rows.append(row)
        where = f"line {n} ({row['upstream']})"
        st = row["status"]
        if st not in STATUSES:
            problems.append(f"{where}: unknown status {st!r}")
            continue
        if row["repro"] not in ("", "repro"):
            problems.append(f"{where}: repro is {row['repro']!r}")
        listed = iron_names(row["iron"])
        if st in BOUND and not listed:
            problems.append(f"{where}: {st} but names no Iron declaration")
        if st not in BOUND and listed:
            problems.append(f"{where}: {st} but names {row['iron']}")
        for name in listed:
            if name not in names:
                problems.append(f"{where}: {name} is not declared in src/stdlib/ml*.iron")
        if st == "verified":
            ev = row["evidence"].split()
            if len(ev) < 2:
                problems.append(f"{where}: verified needs a test and a program")
                continue
            if ev[0] not in tests:
                problems.append(f"{where}: no ctest named {ev[0]}")
            sources = []
            for prog in ev[1:]:
                p = os.path.join(ml, prog + ".iron")
                if not os.path.isfile(p):
                    problems.append(f"{where}: no program tests/integration/ml/{prog}.iron")
                else:
                    sources.append(open(p, encoding="utf-8").read())
            for name in listed:
                last = name.split(".")[-1]
                if sources and not any(re.search(r"\b" + re.escape(last) + r"\b", s) for s in sources):
                    problems.append(f"{where}: {name} is not used by {' '.join(ev[1:])}")
        elif row["evidence"]:
            problems.append(f"{where}: {st} with evidence {row['evidence']!r}")
        cuda = row["cuda"]
        if st != "verified":
            if cuda:
                problems.append(f"{where}: {st} with cuda {cuda!r}")
        elif cuda not in CUDA:
            problems.append(f"{where}: cuda is {cuda!r}, not one of {', '.join(CUDA)}")
        elif cuda == "test_ml_frontend_gpu":
            progs = [e for e in row["evidence"].split()[1:] if e.startswith("frontend/")]
            ok = False
            for prog in progs:
                p = os.path.join(ml, prog + ".iron")
                if os.path.isfile(p) and "cuda" in open(p, encoding="utf-8").read():
                    ok = True
            if not ok:
                problems.append(f"{where}: cuda is test_ml_frontend_gpu and no evidence program under frontend/ takes a device")
        elif cuda == "test_ml_gpu":
            text = gpu_pass_sources(ml, problems)
            if not any(re.search(r"\b" + re.escape(name.split(".")[-1]) + r"\b", text) for name in listed):
                problems.append(f"{where}: cuda is test_ml_gpu and no program of the GPU pass uses {row['iron']}")

    if inc:
        modules, optim = header_lists(inc)
        listed = {r["upstream"][len("torch::nn::"):] for r in rows if r["surface"] == "nn.module"}
        for m in sorted(modules - listed):
            problems.append(f"nn.module: torch::nn::{m} is declared by the headers but not listed")
        for m in sorted(listed - modules):
            problems.append(f"nn.module: torch::nn::{m} is listed but not declared by the headers")
        listed = {r["upstream"][len("torch::optim::"):] for r in rows if r["surface"] == "optim"}
        for m in sorted(optim - listed):
            problems.append(f"optim: torch::optim::{m} is declared by the headers but not listed")

    counts = {}
    for r in rows:
        counts.setdefault(r["surface"], {}).setdefault(r["status"], 0)
        counts[r["surface"]][r["status"]] += 1
    for surface in sorted(counts):
        parts = ", ".join(f"{s} {counts[surface][s]}" for s in STATUSES if s in counts[surface])
        print(f"{surface}: {parts}")
    on_cuda = {}
    for r in rows:
        if r["status"] == "verified":
            on_cuda[r.get("cuda", "")] = on_cuda.get(r.get("cuda", ""), 0) + 1
    print("verified rows on cuda:0: " + ", ".join(f"{k} {on_cuda.get(k, 0)}" for k in CUDA))
    open_repro = [r for r in rows if r["repro"] == "repro" and r["status"] != "verified"]
    if open_repro:
        print("repro rows not verified:")
        for r in open_repro:
            print(f"  {r['status']}: {r['upstream']}")
    if problems:
        for p in problems:
            print("FAIL " + p)
        print(f"frontend_inventory FAIL: {len(problems)}")
        return 1
    print("frontend_inventory OK" + (" (headers)" if inc else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
