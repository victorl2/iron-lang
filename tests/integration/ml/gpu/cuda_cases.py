#!/usr/bin/env python3
"""cuda_cases.py -- what each parity case does on cuda:0 (#2812).

    cuda_cases.py CPU.iron.out CUDA.iron.out CUDA.verdicts.txt cuda_gaps.txt cuda_cases.tsv [--write]

Reads the Iron side's output of the CPU run and of the CUDA run of the
parity test, the verdicts of the CUDA run (`ok|FAIL INDEX CASE OVERLOAD`,
run_parity.sh with IRON_ML_PARITY_EVIDENCE) and the list of known gaps,
and gives every case one word:

  device       the case agrees with native C++ on cuda:0, and at least one
               tensor it prints (a result, a changed input, a gradient) is
               on cuda:0
  host         it agrees and gives a result, and nothing it prints is on
               the device: the result is a number, a Bool or an element
               type, or the case names no device and its tensor is made on
               the CPU (its twin NAME_dev is the case on the device)
  error        it raises the same error on cuda:0 as native C++ there, and
               raises on the CPU too: the case checks an error path
  gap:CAUSE    it gives a value on the CPU and raises on cuda:0, as native
               C++ does there; CAUSE is its word in cuda_gaps.txt

cuda_cases.tsv (`case<TAB>overload<TAB>word`) is the record of the last
run; src/ml/gen/ml_ops.py reads it for the `cuda` column of the operator
inventory, so the column says what ran on a device and not what was
meant to. Without --write the record must equal what the outputs give
(run scripts/ml/gpu_run.sh, then this with --write, then `ml_ops.py
generate`, when cases are added or a gap closes). A case that differs
from native C++ on cuda:0 is a failure either way and is never recorded.
Exit 0 when the outputs and the record agree, 1 otherwise.
"""
import os
import sys

HEADER = """# cuda_cases.tsv -- what each parity case did on cuda:0 in the last GPU
# run (scripts/ml/gpu_run.sh, step cuda-cases; written by
# tests/integration/ml/gpu/cuda_cases.py --write; do not edit). The words
# are explained there. src/ml/gen/ml_ops.py derives the `cuda` column of
# src/ml/gen/inventory.tsv from this file.
"""


def cases(path):
    """Case name -> (raises, prints a tensor on cuda:0)."""
    out = {}
    order = []
    name = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("case "):
                name = line.split()[1]
                out[name] = [False, False]
                order.append(name)
            elif name is not None and line.startswith("  error kind="):
                out[name][0] = True
            elif name is not None and line.startswith("  ") and " device=cuda:" in line:
                out[name][1] = True
    return out, order


def main(argv):
    write = "--write" in argv
    args = [a for a in argv[1:] if a != "--write"]
    if len(args) != 5:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    cpu, _ = cases(args[0])
    cuda, order = cases(args[1])
    verdicts = {}
    ids = {}
    with open(args[2], encoding="utf-8") as f:
        for line in f:
            parts = line.split()
            if len(parts) == 4:
                verdicts[parts[2]] = parts[0]
                ids[parts[2]] = parts[3]
    causes = {}
    with open(args[3], encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if line and not line.startswith("#"):
                parts = line.split("\t")
                causes[parts[0]] = parts[1] if len(parts) > 1 else ""
    if not cuda or set(cpu) != set(cuda) or set(cuda) != set(verdicts):
        print("cuda_cases FAIL: the outputs hold different cases (%d on the CPU, %d on cuda:0, %d verdicts)"
              % (len(cpu), len(cuda), len(verdicts)))
        return 1
    bad = 0
    words = {}
    for c in order:
        if verdicts[c] != "ok":
            bad += 1
            print("FAIL %s: differs from native C++ on cuda:0" % c)
            continue
        raises, on_device = cuda[c]
        if raises and not cpu[c][0]:
            if not causes.get(c):
                bad += 1
                print("FAIL %s: a value on the CPU and an error on cuda:0, not in cuda_gaps.txt" % c)
                continue
            words[c] = "gap:" + causes[c]
        elif raises:
            words[c] = "error"
        elif on_device:
            words[c] = "device"
        else:
            words[c] = "host"
    if bad:
        print("cuda_cases FAIL: %d case(s) above" % bad)
        return 1
    text = HEADER + "case\toverload\tcuda\n" + "".join("%s\t%s\t%s\n" % (c, ids[c], words[c]) for c in order)
    totals = {}
    for w in words.values():
        totals[w.split(":")[0]] = totals.get(w.split(":")[0], 0) + 1
    summary = ", ".join("%d %s" % (totals.get(k, 0), k) for k in ("device", "host", "error", "gap"))
    if write:
        with open(args[4], "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        print("cuda_cases OK: wrote %d cases (%s)" % (len(order), summary))
        return 0
    old = ""
    if os.path.exists(args[4]):
        with open(args[4], encoding="utf-8") as f:
            old = f.read()
    if old != text:
        have = {}
        for line in old.split("\n"):
            parts = line.split("\t")
            if len(parts) == 3 and not line.startswith("#") and parts[0] != "case":
                have[parts[0]] = parts[2]
        shown = 0
        for c in order:
            if have.get(c) != words[c]:
                shown += 1
                if shown <= 40:
                    print("FAIL %s: recorded as %s, this run gives %s" % (c, have.get(c, "nothing"), words[c]))
        for c in sorted(set(have) - set(words)):
            shown += 1
            if shown <= 40:
                print("FAIL %s: recorded and no longer a case" % c)
        print("cuda_cases FAIL: %d case(s) differ from the record (or its order); rewrite it with --write and run"
              " `python3 src/ml/gen/ml_ops.py generate`" % shown)
        return 1
    print("cuda_cases OK: %d cases as recorded (%s)" % (len(order), summary))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
