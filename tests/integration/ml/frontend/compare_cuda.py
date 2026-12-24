#!/usr/bin/env python3
"""compare_cuda.py -- two outputs of a front end program on cuda:0 (#2812).

    compare_cuda.py PROGRAM cuda_bounds.txt A.out B.out

The outputs must be the same lines. The one exception is a line whose
label cuda_bounds.txt names for PROGRAM: its values (the bits of doubles
after `values=[`) may differ, each pair by at most the bound stated there
relative to the larger magnitude of the two (absolutely when both are
under 1); everything before the values must still be equal. Prints the
lines that differ, and `within bounds: N lines, largest difference D` when
a bounded line differed. Exit 0 when the outputs agree, 1 otherwise.

    compare_cuda.py --errors PROGRAM cuda_errors.txt CPU.out CUDA.out

The Iron side's output on the CPU and on cuda:0. Two sides that both raise
on the device print the same `LABEL: error` and agree, so an operation
that works on the CPU and raises on the device would pass unseen (#2835
was hidden this way in the operator parity test). Every label that prints
a value on the CPU and `error` on the device must be a line of
cuda_errors.txt for PROGRAM, and every line there must still be such a
label, so the list shrinks when a cause is fixed.
"""
import re
import struct
import sys


def bounds(path, program):
    out = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != 4:
                sys.exit(f"{path}:{n}: want program<TAB>label pattern<TAB>bound<TAB>reason")
            if parts[0] == program:
                out.append((re.compile(parts[1]), float(parts[2])))
    return out


def values(text):
    return [struct.unpack("<d", struct.pack("<q", int(v)))[0] for v in text.split()]


def errors(argv):
    """compare_cuda.py --errors PROGRAM cuda_errors.txt CPU.out CUDA.out"""
    program = argv[2]
    listed = {}
    with open(argv[3], encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != 3 or not parts[2]:
                sys.exit(f"{argv[3]}:{n}: want program<TAB>label<TAB>cause")
            if parts[0] == program:
                listed[parts[1]] = parts[2]

    def labels(path):
        out = {}
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                if ": " in line:
                    label, rest = line.rstrip("\n").split(": ", 1)
                    out[label] = rest == "error"
        return out

    cpu, cuda = labels(argv[4]), labels(argv[5])
    gaps = sorted(l for l in cuda if cuda[l] and l in cpu and not cpu[l])
    bad = 0
    for l in gaps:
        if l not in listed:
            bad += 1
            print(f"`{l}` is a value on the CPU and an error on the device, and cuda_errors.txt does not name it")
    for l in sorted(listed):
        if l not in gaps:
            bad += 1
            print(f"`{l}` is listed ({listed[l]}) and is no longer an error on the device only: remove its line")
    if bad:
        return 1
    if gaps:
        causes = {}
        for l in gaps:
            causes[listed[l]] = causes.get(listed[l], 0) + 1
        print("errors on the device only: %d, all listed (%s)"
              % (len(gaps), ", ".join("%d %s" % (causes[k], k) for k in sorted(causes))))
    return 0


def main(argv):
    if len(argv) == 6 and argv[1] == "--errors":
        return errors(argv)
    if len(argv) != 5:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    limits = bounds(argv[2], argv[1])
    with open(argv[3], encoding="utf-8", errors="replace") as f:
        a = f.read().split("\n")
    with open(argv[4], encoding="utf-8", errors="replace") as f:
        b = f.read().split("\n")
    bad = 0
    bounded = 0
    worst = 0.0
    if len(a) != len(b):
        print(f"{len(a)} lines against {len(b)}")
        bad += 1
    for n, (x, y) in enumerate(zip(a, b), 1):
        if x == y:
            continue
        limit = None
        for pattern, bound in limits:
            if pattern.match(x):
                limit = bound
        ok = False
        if limit is not None and "values=[" in x and "values=[" in y:
            hx, vx = x.split("values=[", 1)
            hy, vy = y.split("values=[", 1)
            try:
                fx, fy = values(vx.rstrip("]")), values(vy.rstrip("]"))
            except (ValueError, struct.error):
                fx, fy = [], [0.0]
            if hx == hy and len(fx) == len(fy):
                ok = True
                for p, q in zip(fx, fy):
                    if p == q or (p != p and q != q):
                        continue
                    d = abs(p - q) / max(1.0, abs(p), abs(q))
                    if not d <= limit:
                        ok = False
                    worst = max(worst, d)
        if ok:
            bounded += 1
        else:
            bad += 1
            if bad <= 40:
                print(f"line {n}:\n- {x[:600]}\n+ {y[:600]}")
    if bad:
        print(f"{bad} lines differ")
        return 1
    if bounded:
        print(f"within bounds: {bounded} lines, largest difference {worst:.3g}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
