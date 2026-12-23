#!/usr/bin/env python3
"""cuda_gaps.py -- parity cases that work on the CPU and raise on cuda:0 (#2451).

    cuda_gaps.py CPU.iron.out CUDA.iron.out cuda_gaps.txt [--write]

The parity test compares Iron with native C++ on one device, so an operator
that raises on cuda:0 in both passes it: on 2026-12-23 it passed while 178
cases (prod, det, lgamma, ...) raised on the GPU for want of a library in
the package. This check reads the Iron side's output of the CPU run and of
the CUDA run (run_parity.sh with IRON_ML_PARITY_EVIDENCE) and compares
them case by case:

  a gap    the case prints no error on the CPU and an error on cuda:0.

Every gap must be a line of cuda_gaps.txt (`case<TAB>cause`), and every
line there must still be a gap, so the list shrinks when a cause is fixed.
A cause is a word explained in the comments at the top of the list; a new
gap goes there only with its issue. --write prints the list the two
outputs give, with `unclassified` as the cause of a case not listed yet.
Exit 0 when the outputs and the list agree, 1 otherwise.
"""
import sys


def cases(path):
    """Case name -> [has an error, the error's kind and the last line of its message]."""
    out = {}
    name = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("case "):
                name = line.split()[1]
                out[name] = [False, ""]
            elif name is not None and line.startswith("  error kind="):
                out[name][0] = True
                out[name][1] = line.strip()[:160]
            elif name is not None and out[name][0] and line.strip() and out[name][1].endswith("message="):
                # A message of several lines (a kernel's source, then what
                # went wrong): keep its last line.
                out[name].append(line.strip()[:160])
    for v in out.values():
        if len(v) > 2:
            v[1] = v[1] + " ... " + v[-1]
            del v[2:]
    return out


def main(argv):
    write = "--write" in argv
    args = [a for a in argv[1:] if a != "--write"]
    if len(args) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    cpu, cuda = cases(args[0]), cases(args[1])
    listed = {}
    with open(args[2], encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != 2 or not parts[1]:
                print("cuda_gaps FAIL: %s:%d is not `case<TAB>cause`" % (args[2], n))
                return 1
            listed[parts[0]] = parts[1]
    if not cpu or set(cpu) != set(cuda):
        print("cuda_gaps FAIL: the two outputs hold different cases (%d on the CPU, %d on cuda:0, %d in both)"
              % (len(cpu), len(cuda), len(set(cpu) & set(cuda))))
        return 1
    gaps = sorted(c for c in cpu if not cpu[c][0] and cuda[c][0])
    if write:
        for c in gaps:
            print("%s\t%s" % (c, listed.get(c, "unclassified")))
        return 0
    bad = 0
    for c in gaps:
        if c not in listed:
            bad += 1
            print("FAIL %s: a value on the CPU, on cuda:0 %s" % (c, cuda[c][1]))
    for c in sorted(listed):
        if c not in gaps:
            bad += 1
            print("FAIL %s: listed (%s) and no longer a gap: remove its line" % (c, listed[c]))
        elif listed[c] == "unclassified":
            bad += 1
            print("FAIL %s: listed without a cause" % c)
    causes = {}
    for c in gaps:
        causes[listed.get(c, "unlisted")] = causes.get(listed.get(c, "unlisted"), 0) + 1
    summary = ", ".join("%d %s" % (causes[k], k) for k in sorted(causes)) or "none"
    if bad:
        print("cuda_gaps FAIL: %d line(s) above; %d of %d cases are gaps (%s)" % (bad, len(gaps), len(cpu), summary))
        return 1
    print("cuda_gaps OK: %d of %d cases give a value on the CPU and an error on cuda:0, all listed (%s)"
          % (len(gaps), len(cpu), summary))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
