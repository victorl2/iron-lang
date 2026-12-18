#!/usr/bin/env python3
"""The calibration a change to the thread rule needs (docs/dev/BORROW-CHECK.md).

Runs tests/fuzz/thread_fuzz.py over the same seeds in every writing with two
compilers, the one of main and the changed one, and prints for each writing
what each compiler accepts and rejects and every seed whose answer differs:

    thread_calibration.py OLD_IRONC NEW_IRONC OUTDIR [FIRST COUNT] [-jN]

FIRST and COUNT default to 1 and 6000. For each writing and compiler:

    accept, reject           what the checker said
    accepted with a race     must be 0 (the generator's MISSED)
    rejected without a race  the model ran the program and found no race
    ok, strict, loose, gap, other   the generator's results (its header)

The `--takes` writing (take() of an optional field as the write) is run with
the new compiler only, plain and with three other writings: a compiler from
before #1473 rejects those programs for another reason.

Exit status 1 when the new compiler accepts a program with a race.
"""
import collections
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FUZZ = os.path.join(HERE, '..', 'tests', 'fuzz', 'thread_fuzz.py')

WRITINGS = [
    [], ['--handles'], ['--closures'], ['--handles', '--closures'],
    ['--globals'], ['--handles', '--globals'],
    ['--globals', '--blocks'], ['--handles', '--globals', '--blocks'],
    ['--globals', '--deep'], ['--handles', '--globals', '--deep'],
    ['--values'], ['--handles', '--values'],
    ['--objects'], ['--handles', '--objects'], ['--closures', '--objects'],
    ['--unfollowed'], ['--handles', '--unfollowed'],
    ['--places'], ['--handles', '--places'], ['--closures', '--places'], ['--objects', '--places'],
    ['--parallel'], ['--handles', '--parallel'], ['--objects', '--parallel'],
    ['--places', '--parallel'],
    ['--elements'], ['--parallel', '--elements'], ['--handles', '--parallel', '--elements'],
]
TAKES = [[], ['--closures'], ['--objects'], ['--globals', '--blocks']]


def run(ironc, flags, outdir, first, count, jobs):
    shutil.rmtree(outdir, ignore_errors=True)
    os.makedirs(outdir)
    subprocess.run([sys.executable, FUZZ, 'run', ironc, outdir, str(first), str(count),
                    f'-j{jobs}'] + flags, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    res = {}
    with open(os.path.join(outdir, 'thread_results.jsonl')) as f:
        for line in f:
            j = json.loads(line)
            res[j['seed']] = (j.get('checker'), j['status'], bool(j.get('races')),
                              (j.get('why') or '')[:160])
    shutil.rmtree(outdir, ignore_errors=True)
    return res


def counts(res):
    c = collections.Counter()
    for checker, status, racy, _ in res.values():
        c[status] += 1
        if checker in ('accept', 'reject'):
            c[checker] += 1
        if checker == 'accept' and racy and status != 'gap':
            c['accepted with a race'] += 1
        if checker == 'reject' and not racy:
            c['rejected without a race'] += 1
    c.setdefault('accepted with a race', 0)
    return dict(sorted(c.items()))


def main(argv):
    args = [a for a in argv[1:] if not a.startswith('-j')]
    jobs = next((int(a[2:]) for a in argv if a.startswith('-j')), 8)
    if len(args) not in (3, 5):
        print(__doc__)
        return 2
    old, new, outdir = os.path.abspath(args[0]), os.path.abspath(args[1]), args[2]
    first, count = (int(args[3]), int(args[4])) if len(args) == 5 else (1, 6000)
    bad = changed = 0
    for flags in WRITINGS:
        a = run(old, flags, os.path.join(outdir, 'old'), first, count, jobs)
        b = run(new, flags, os.path.join(outdir, 'new'), first, count, jobs)
        ca, cb = counts(a), counts(b)
        print(f'== {" ".join(flags) or "plain"}\n  old: {ca}\n  new: {cb}', flush=True)
        bad += cb['accepted with a race']
        for seed in sorted(a):
            if a[seed][:2] != b.get(seed, (None, None))[:2]:
                changed += 1
                print(f'  seed {seed}: old {a[seed]} -> new {b.get(seed)}', flush=True)
    for flags in TAKES:
        b = run(new, flags + ['--takes'], os.path.join(outdir, 'new'), first, count, jobs)
        cb = counts(b)
        print(f'== --takes {" ".join(flags)}\n  new: {cb}', flush=True)
        bad += cb['accepted with a race']
        for seed, v in sorted(b.items()):
            if v[1] != 'ok':
                print(f'  seed {seed}: {v}', flush=True)
    print(f'thread_calibration: {changed} seed(s) answered differently, '
          f'{bad} accepted with a race by the new compiler')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
