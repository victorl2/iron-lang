#!/usr/bin/env python3
"""The generators and the verdict of prog_fuzz.py (#3209).

    prog_fuzz_verdict.py IRONC OUTDIR

1. The first suite program of every area gets from `ironc check` the verdict
   its generator computed: a declaration that every program of an area starts
   with and that does not compile shows here in seconds.
2. A program that must not build passes only for its own reason. The first
   such program of `keeper` passes as it is, and fails once it also names a
   type that does not exist: 34 programs of two areas passed that way while
   none of their areas compiled.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

import prog_fuzz

STRAY = '\nfunc stray(h: NoSuchType) -> Int {\n    return 0\n}\n'


def first_program(ironc, outdir, area, seed, text, expected):
    """None, or what is wrong with the verdict on one program."""
    d = os.path.join(outdir, area)
    os.makedirs(d, exist_ok=True)
    for name, content in (expected.files or {}).items():
        with open(os.path.join(d, name), 'w', encoding='utf-8', newline='') as f:
            f.write(content)
    src = os.path.join(d, f'{area}_{seed}.iron')
    with open(src, 'w', encoding='utf-8') as f:
        f.write(text)
    r = subprocess.run([ironc, 'check', '--borrow-check=off', src], capture_output=True, text=True,
                       encoding='utf-8', errors='replace')
    out = r.stdout + r.stderr
    codes = set(re.findall(r'error\[(E\d{4})\]', out))
    want = expected.errors or set()
    if want:
        good = r.returncode != 0 and codes & want and not codes - want - expected.also
    else:
        good = r.returncode == 0
    if good:
        return None
    return (f'{src}: expected {" or ".join(sorted(want)) or "no error"}, '
            f'exit {r.returncode}:\n{out[:2000]}')


def rejected_program(area):
    for seed in prog_fuzz.SUITE[area]:
        text, expected = prog_fuzz.make_program(area, seed)
        if expected.errors:
            return text, expected
    raise SystemExit(f'no suite program of {area} must be rejected')


def main(argv):
    ironc, outdir = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    bad = []
    areas = {}
    for key, seeds in prog_fuzz.SUITE.items():
        areas.setdefault(key[:-5] if key.endswith('_opts') else key, list(seeds)[0])
    # (made here and not in the workers: the model of `conc` runs threads of
    # its own and must be called from the main one)
    programs = [(a, s, *prog_fuzz.make_program(a, s)) for a, s in areas.items()]
    with ThreadPoolExecutor(4) as pool:
        jobs = [pool.submit(first_program, ironc, outdir, *p) for p in programs]
        bad += [j.result() for j in jobs if j.result()]

    text, expected = rejected_program('keeper')
    status = [prog_fuzz.check_text(ironc, os.path.join(outdir, name), name, t, expected)[0]
              for name, t in (('own_reason', text), ('stray_reason', text + STRAY))]
    if status != ['ok', 'compile']:
        bad.append(f'rejected for its own reason, and for another as well: {status}, '
                   "expected ['ok', 'compile']")
    print('\n'.join(bad) if bad else f'{len(areas)} areas and the verdict ok')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
