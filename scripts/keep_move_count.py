#!/usr/bin/env python3
"""Count what the move of a kept copy does over a set of programs (#2034,
docs/dev/KEEP-MOVE.md).

    keep_move_count.py IRONC FILE_OR_DIR... [-j N] [--list]

Builds every .iron file given (or found under a directory) with
`ironc build --emit-c` and IRON_KEEP_MOVE_REPORT=2, and prints:

  - the copies of a whole parameter, each counted once however many
    programs contain it, split into the standard library's and the
    programs' own: how many can hand the parameter over, and why the
    others cannot;
  - the calls that pass a whole parameter on to a function that keeps it
    (`func wrap(r: Row) { self.add(r) }`): how many can hand it on;
  - the calls of a function that keeps or passes on: how many hand their
    argument over, and why the others do not. A call inside a function
    that has an owning form is reported for both forms; it is counted
    once, as handed over when the owning form hands it on.

Files ironc rejects are skipped and counted. --list prints every line.
"""
import collections
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

COPY = re.compile(r'^keep-move: (\S+):(\d+): copy of `(\w+)` in (\S+): (can hand it over|stays a copy: (.*))$')
HANDS = re.compile(r'^keep-move: (\S+):(\d+): (\S+) hands `(\w+)` to (\S+)$')
PASS = re.compile(r'^keep-move: (\S+):(\d+): (\S+) passes `(\w+)` on to (\S+): (can hand it over|stays lent: (.*))$')
LENDS = re.compile(r'^keep-move: (\S+):(\d+): (\S+) lends `(\w+)` to (\S+): (.*)$')


def one(args):
    ironc, path = args
    with tempfile.TemporaryDirectory() as w:
        env = dict(os.environ, IRON_KEEP_MOVE_REPORT='2')
        env.pop('IRON_LIR_SKIP', None)
        try:
            p = subprocess.run([ironc, 'build', '--emit-c', path], cwd=w, env=env,
                               capture_output=True, text=True, timeout=300)
        except subprocess.TimeoutExpired:
            return path, None, []
        return path, p.returncode, [ln for ln in (p.stdout + p.stderr).splitlines()
                                    if ln.startswith('keep-move: ')]


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    ironc = os.path.abspath(argv[1])
    jobs, listing, roots = 8, False, []
    rest = argv[2:]
    while rest:
        a = rest.pop(0)
        if a == '-j':
            jobs = int(rest.pop(0))
        elif a == '--list':
            listing = True
        else:
            roots.append(a)
    files = []
    for r in roots:
        if os.path.isdir(r):
            for d, _, fs in os.walk(r):
                files += [os.path.join(d, f) for f in fs if f.endswith('.iron')]
        else:
            files.append(r)
    files = sorted(os.path.abspath(f) for f in files)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, f) for f in files]))

    copies = {}        # (file, line, param) -> (function, verdict, stdlib)
    fn_stdlib = {}     # function -> its copy is in the standard library
    handed = collections.Counter()
    lent = collections.Counter()
    lent_why = {True: collections.Counter(), False: collections.Counter()}
    built = rejected = 0
    calls = {}         # (program, file, line, parameter, callee) -> the line's match
    passes = {}        # (file, line, param, callee) -> (verdict, stdlib)
    for path, rc, lines in results:
        if rc != 0:
            rejected += 1
            continue
        built += 1
        for ln in lines:
            if listing:
                print(ln)
            m = COPY.match(ln)
            if m:
                std = '/src/stdlib/' in m.group(1)
                copies[(m.group(1), m.group(2), m.group(3))] = (m.group(4), m.group(6), std)
                fn_stdlib[m.group(4)] = std
                continue
            m = PASS.match(ln)
            if m:
                std = '/src/stdlib/' in m.group(1)
                passes[(m.group(1), m.group(2), m.group(4), m.group(5))] = (m.group(7), std)
                # (a function that passes on is the library's when it is there)
                fn_stdlib.setdefault(m.group(3), std)
                continue
            m = HANDS.match(ln) or LENDS.match(ln)
            if m:
                key = (path, m.group(1), m.group(2), m.group(4), m.group(5))
                if key not in calls or m.re is HANDS:
                    calls[key] = m
    for m in calls.values():
        std = fn_stdlib.get(m.group(5), False)
        if m.re is HANDS:
            handed[std] += 1
        else:
            lent[std] += 1
            lent_why[std][m.group(6)] += 1
    print(f'{built} programs built, {rejected} not built (rejected by ironc or timed out)')
    for std, name in ((True, 'standard library'), (False, 'programs')):
        mine = [v for v in copies.values() if v[2] == std]
        can = sum(1 for v in mine if v[1] is None)
        print(f'\ncopies of a whole parameter in the {name}: {len(mine)}, '
              f'{can} can hand the parameter over')
        why = collections.Counter(v[1] for v in mine if v[1] is not None)
        for k, n in why.most_common():
            print(f'    {n:5d}  stays a copy: {k}')
        mine = [v for v in passes.values() if v[1] == std]
        can = sum(1 for v in mine if v[0] is None)
        print(f'calls that pass a whole parameter on to such a function in the {name}: '
              f'{len(mine)}, {can} can hand it on')
        total = handed[std] + lent[std]
        print(f'calls of those that can: {total}, {handed[std]} hand the argument over')
        for k, n in lent_why[std].most_common():
            print(f'    {n:5d}  lends: {k}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
