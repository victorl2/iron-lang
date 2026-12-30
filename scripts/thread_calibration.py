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

The `--default` writings are built without the checker: no marker and
`--borrow-check=off`. There a race counts when it is between two turns of
one parallel `for`, and `gap` is such a race that only a check of the
checked modes finds (docs/dev/BORROW-CHECK.md, #2216). With `--turns` such
a build may also reject a program its rule accepts and whose turns do not
race (the generator's NARROW, #2325), which must be 0 as well.

The `--takes` writing (take() of an optional field as the write) is run with
the new compiler only, plain and with three other writings: a compiler from
before #1473 rejects those programs for another reason.

Exit status 1 when the new compiler accepts a program with a race, or
answers NARROW.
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
    # #2214: a new object made by a function.
    ['--made'], ['--made', '--handles'], ['--made', '--parallel'],
    # #2216: no marker and `--borrow-check=off`. Only the races between two
    # turns of one parallel `for` count (the generator's `--default`), and
    # the seeds that changed are counted by what changed, not listed.
    ['--default', '--parallel'], ['--default', '--handles', '--parallel'],
    ['--default', '--objects', '--parallel'], ['--default', '--places', '--parallel'],
    ['--default', '--made', '--parallel'],
    # #2215 in a default build: another turn's element of a list in a
    # `shared` object, reached through a second binding.
    ['--default', '--parallel', '--elements'],
    # #2323: a writable view of a list of `--elements`, room made in it,
    # and a read-only view.
    ['--views'], ['--parallel', '--views'], ['--handles', '--parallel', '--views'],
    ['--default', '--parallel', '--views'],
    # #2329: a list under a second name made before the loop: a checked
    # pointer to the object that holds it, a row of a list of lists in place.
    ['--pointers'], ['--parallel', '--pointers'],
    ['--handles', '--parallel', '--elements', '--pointers'],
    # #2429: a pointer in a default build.
    ['--default', '--parallel', '--pointers'],
    # #2301: the loop in a lambda or in a task.
    ['--wrapped', '--parallel'], ['--default', '--wrapped', '--parallel'],
    # #2305: the loop in a function given one list under two names.
    ['--twins'], ['--twins', '--parallel'], ['--default', '--twins', '--parallel'],
    # #2429: the list in a `shared` object, given under a second handle.
    ['--default', '--second', '--parallel'],
    # #2325: globals the turns of a parallel `for` use through functions.
    ['--turns', '--parallel'], ['--default', '--turns', '--parallel'],
    ['--default', '--turns', '--handles', '--parallel'],
    ['--default', '--turns', '--wrapped', '--parallel'],
    # #2353: a task with no handle started through a lambda.
    ['--started'], ['--started', '--handles'], ['--started', '--closures'],
    ['--started', '--objects'], ['--started', '--globals'], ['--started', '--parallel'],
    ['--started', '--wrapped', '--parallel'],
    # #2410: a `var` object reached as what `get` lends of a list or a map.
    ['--lent', '--objects'], ['--lent', '--handles', '--objects'],
    ['--lent', '--closures', '--objects'], ['--lent', '--objects', '--parallel'],
    ['--default', '--lent', '--objects', '--parallel'],
    ['--lent', '--turns', '--parallel'], ['--default', '--lent', '--turns', '--parallel'],
    ['--default', '--lent', '--turns', '--wrapped', '--parallel'],
    # and the elements of a list the turns use, each reached through `get`.
    ['--lent', '--elements'], ['--lent', '--parallel', '--elements'],
    ['--lent', '--handles', '--parallel', '--elements'],
    ['--default', '--lent', '--parallel', '--elements'],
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
    c.setdefault('NARROW', 0)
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
    # THREAD_CAL_SLICE=a:b runs the writings a to b-1 of WRITINGS only (and
    # the `--takes` ones when b is past the end): the whole list takes more
    # than two hours on a busy machine.
    lo, hi = 0, len(WRITINGS) + 1
    if os.environ.get('THREAD_CAL_SLICE'):
        lo, hi = (int(x) for x in os.environ['THREAD_CAL_SLICE'].split(':'))
    writings, takes = WRITINGS[lo:hi], TAKES if hi > len(WRITINGS) else []
    for flags in writings:
        a = run(old, flags, os.path.join(outdir, 'old'), first, count, jobs)
        b = run(new, flags, os.path.join(outdir, 'new'), first, count, jobs)
        ca, cb = counts(a), counts(b)
        print(f'== {" ".join(flags) or "plain"}\n  old: {ca}\n  new: {cb}', flush=True)
        bad += cb['accepted with a race'] + cb['NARROW']
        moved = collections.Counter()
        for seed in sorted(a):
            if a[seed][:2] != b.get(seed, (None, None))[:2]:
                changed += 1
                if '--default' in flags:
                    moved[(a[seed][:2], b.get(seed, (None, None))[:2])] += 1
                else:
                    print(f'  seed {seed}: old {a[seed]} -> new {b.get(seed)}', flush=True)
        for (was, now), n in sorted(moved.items()):
            print(f'  {n} seed(s): old {was} -> new {now}', flush=True)
    for flags in takes:
        b = run(new, flags + ['--takes'], os.path.join(outdir, 'new'), first, count, jobs)
        cb = counts(b)
        print(f'== --takes {" ".join(flags)}\n  new: {cb}', flush=True)
        bad += cb['accepted with a race']
        for seed, v in sorted(b.items()):
            if v[1] != 'ok':
                print(f'  seed {seed}: {v}', flush=True)
    print(f'thread_calibration: {changed} seed(s) answered differently, '
          f'{bad} accepted with a race or NARROW by the new compiler')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
