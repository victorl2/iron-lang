#!/usr/bin/env python3
"""A parallel `for` whose body ends with bindings that have the names of the
outer ones is held to the same errors as without them (#2306).

    parallel_same_name.py IRONC OUTDIR [FIRST COUNT] [-jN]

A name declared at the end of a body changes nothing the body does. Every
program is checked as it is and with `val <name> = 0`, one for each binding
declared above the loop, written before the closing brace of every parallel
`for`; the errors, by code and line, have to be the same without the
borrow checker and with --borrow-check=on. The programs are those of
thread_fuzz.py
(--parallel --elements) from seed FIRST on, COUNT of them, and every
fixture under tests/ that is rejected with E0208 or whose name says
parallel.
"""
import concurrent.futures
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TESTS = os.path.dirname(HERE)
LOOP = re.compile(r'^(\s*)for .* parallel \{\s*(?:(?://|--).*)?$')
DECL = re.compile(r'^\s*(?:val|var) ([A-Za-z_]\w*)\b')


def renamed(text):
    """The program with the bindings added, and the line each line came from."""
    lines = text.split('\n')
    ends = {}
    for at, line in enumerate(lines):
        m = LOOP.match(line)
        if not m:
            continue
        close = next((k for k in range(at + 1, len(lines))
                      if re.match(re.escape(m.group(1)) + r'\}', lines[k])), None)
        if close is None:
            continue
        inside = {d.group(1) for d in map(DECL.match, lines[at:close]) if d}
        start = max((k for k in range(at) if re.match(r'\S.*\{\s*$', lines[k])), default=0)
        names = []
        for d in map(DECL.match, lines[start:at]):
            if d and d.group(1) not in inside and d.group(1) != '_' and d.group(1) not in names:
                names.append(d.group(1))
        ends[close] = [m.group(1) + '    val %s = 0' % n for n in names]
    out, origin = [], {}
    for at, line in enumerate(lines):
        out += ends.get(at, [])
        out.append(line)
        origin[len(out)] = at + 1
    return '\n'.join(out), origin, sum(map(len, ends.values()))


def errors(ironc, path, mode, origin=None):
    run = subprocess.run([ironc, 'check'] + mode + [path], capture_output=True, text=True, timeout=120)
    found = re.findall(r'^error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):', run.stdout + run.stderr, re.M)
    return sorted((code, origin.get(int(line), -int(line)) if origin else int(line))
                  for code, line in found), run.returncode


def compare(ironc, out, name, text):
    """(bindings added, errors of the program, what differs)"""
    twin, origin, added = renamed(text)
    if not added:
        return 0, 0, None
    a, b = os.path.join(out, name + '.iron'), os.path.join(out, name + '_twin.iron')
    for path, body in ((a, text), (b, twin)):
        with open(path, 'w') as f:
            f.write(body)
    count = 0
    for mode in (['--borrow-check=off'], ['--borrow-check=on']):
        want, got = errors(ironc, a, mode), errors(ironc, b, mode, origin)
        count += len(want[0])
        if want != got:
            return added, count, '%s %s: %s, with the names declared later %s' % (b, mode, want, got)
    return added, count, None


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('-j')]
    jobs = next((int(a[2:]) for a in sys.argv if a.startswith('-j')), 4)
    ironc, out = os.path.abspath(args[0]), args[1]
    first, count = (int(args[2]), int(args[3])) if len(args) > 3 else (1, 100)
    os.makedirs(out, exist_ok=True)
    programs = []
    for base, _, files in sorted(os.walk(TESTS)):
        for f in sorted(files):
            if not f.endswith('.iron'):
                continue
            with open(os.path.join(base, f), encoding='utf-8', errors='replace') as h:
                text = h.read()
            if 'parallel {' in text and ('parallel' in f or 'E0208' in text):
                programs.append(('%s_%s' % (os.path.basename(base), f[:-5]), text))
    fixtures = len(programs)

    def seed(n):
        show = [sys.executable, os.path.join(HERE, 'thread_fuzz.py'), 'show', str(n), '--parallel', '--elements']
        return 'seed_%d' % n, subprocess.run(show, capture_output=True, text=True, check=True).stdout

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        programs += pool.map(seed, range(first, first + count))
        results = list(pool.map(lambda p: compare(ironc, out, *p), programs))
    compared = sum(1 for r in results if r[0])
    rejected = sum(1 for r in results if r[1])
    bad = [r[2] for r in results if r[2]]
    for b in bad:
        print('FAIL ' + b)
    print('%d programs (%d fixtures), %d with a name to declare again, %d of them rejected, %d differ'
          % (len(programs), fixtures, compared, rejected, len(bad)))
    # Nothing compared is no comparison.
    if bad or compared < 50 or rejected < 20:
        return 1
    print('parallel_same_name OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
