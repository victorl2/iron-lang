#!/usr/bin/env python3
"""take() on an optional place is the write `place = null` (#1473).

Each case in cases/*.iron.in is written three ways:

  take    @W(p)@ -> eat(p.take())     @N(p)@ -> gone(p.take())
  assign  @W(p)@ -> p = null          (no form for @N@: such a case has no
                                       assign writing)
  call    @W(p)@ -> wipe(p)           @N(p)@ -> wipe_n(p)

where `wipe` is a function of the case that assigns null to its `var`
parameter. The three writings must get the same verdict (the codes of the
errors and their lines; the warnings of a program that is accepted) from `ironc check` without the checker, with
--borrow-check=on and with --borrow-check=strict: a rule that follows an
assignment and not the take would accept a program with the take that it
rejects with the assignment. The verdict of every case is also compared
with expected.txt, so that a case does not silently stop testing a rule.

A difference that is known and explained is listed in differences.txt
(case, mode, writing, verdict); anything else fails.

A case that every writing accepts without the checker is then built and
run in each: what it prints, or how it stops, must be the same too (mode
`run` in the two files), and with valgrind on the PATH none may make a
memory error. --no-run leaves that out, and so does a line
`-- not run: <reason>` in a case.

  gate.py IRONC [--update] [--no-run] [--keep DIR] [case ...]
"""
import os
import re
import resource
import shutil
import subprocess
import sys
import tempfile

VALGRIND = shutil.which('valgrind') is not None
HERE = os.path.dirname(os.path.abspath(__file__))
MODES = [('off', ['--borrow-check=off']), ('on', ['--borrow-check=on']), ('strict', ['--borrow-check=strict'])]
WRITINGS = ['take', 'assign', 'call']
W = re.compile(r'@W\((.*?)\)@')
N = re.compile(r'@N\((.*?)\)@')
# The place is not one that can be written here: each writing has its own
# code for it (E0338 for the take, E0267 for a `var` argument, and the
# codes of an assignment). They count as one verdict.
READ_ONLY = {'E0338', 'E0267', 'E0265', 'E0266', 'E0244', 'E0238', 'E0234', 'E0208',
             'E0203', 'E0235'}
DIAG = re.compile(r'^(error|warning)\[([EW]\d+)\]')
AT = re.compile(r'^\s*--> [^:]+:(\d+):')


def write(text, writing):
    if writing == 'take':
        text = W.sub(lambda m: f'eat({m.group(1)}.take())', text)
        return N.sub(lambda m: f'gone({m.group(1)}.take())', text)
    if writing == 'assign':
        if N.search(text):
            return None
        return W.sub(lambda m: f'{m.group(1)} = null', text)
    text = W.sub(lambda m: f'wipe({m.group(1)})', text)
    return N.sub(lambda m: f'wipe_n({m.group(1)})', text)


def verdict(ironc, path, flags):
    p = subprocess.run([ironc, 'check', '--borrow-check=off'] + flags + [path], capture_output=True, text=True,
                       timeout=120)
    found = set()
    code = None
    for line in (p.stdout + p.stderr).splitlines():
        m = DIAG.match(line)
        if m:
            code = m.group(2)
            continue
        m = AT.match(line)
        if m and code:
            found.add(f'{"read-only" if code in READ_ONLY else code}@{m.group(1)}')
            code = None
    errors = {f for f in found if not f.startswith('W')}
    if p.returncode != 0 and not errors:
        errors.add(f'exit{p.returncode}')
    # a warning counts in a program that is accepted
    found = errors or found
    return ' '.join(sorted(found)) if found else 'ok'


def outcome(ironc, path, exe):
    """What the built program does: its output, or how it stops."""
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                       timeout=300)
    if b.returncode != 0 or not os.path.exists(exe):
        return 'does not build'
    cmd = ['valgrind', '-q', '--error-exitcode=77', exe] if VALGRIND else [exe]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                           preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_CORE, (0, 0)))
    except subprocess.TimeoutExpired:
        return 'does not end'
    if re.search(r'^==\d+== ', r.stderr, re.M):
        return 'memory error'
    if r.returncode == 0:
        return ('prints ' + ' / '.join(r.stdout.split('\n')).strip(' /')).strip()
    first = (r.stderr.strip().splitlines() or ['?'])[0]
    return f'stops: {first}'


def main():
    args = sys.argv[1:]
    update = '--update' in args
    keep = None
    if '--keep' in args:
        keep = args[args.index('--keep') + 1]
        args.remove('--keep')
        args.remove(keep)
    run = '--no-run' not in args
    args = [a for a in args if a not in ('--update', '--no-run')]
    ironc, only = args[0], set(args[1:])
    known = {}
    with open(os.path.join(HERE, 'differences.txt')) as f:
        for line in f:
            line = line.split('#')[0].strip()
            if line:
                case, mode, writing, v = [x.strip() for x in line.split('|', 3)]
                known[(case, mode, writing)] = v
    expected = {}
    path = os.path.join(HERE, 'expected.txt')
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                if '|' in line:
                    case, mode, v = [x.strip() for x in line.split('|', 2)]
                    expected[(case, mode)] = v
    cases = sorted(c[:-len('.iron.in')] for c in os.listdir(os.path.join(HERE, 'cases'))
                   if c.endswith('.iron.in'))
    failures = 0
    seen = {}
    used = set()
    with tempfile.TemporaryDirectory() as tmp:
        out = keep or tmp
        os.makedirs(out, exist_ok=True)
        for case in cases:
            if only and case not in only:
                continue
            with open(os.path.join(HERE, 'cases', case + '.iron.in')) as f:
                text = f.read()
            for mode, flags in MODES:
                got = {}
                for writing in WRITINGS:
                    src = write(text, writing)
                    if src is None:
                        continue
                    # one file name for the three writings: a diagnostic names it
                    d = os.path.join(out, writing)
                    os.makedirs(d, exist_ok=True)
                    p = os.path.join(d, case + '.iron')
                    with open(p, 'w') as f:
                        f.write(src)
                    got[writing] = verdict(ironc, p, flags)
                base = got.get('assign', got['call'])
                seen[(case, mode)] = base
                for writing, v in got.items():
                    if v == base:
                        continue
                    key = (case, mode, writing)
                    used.add(key)
                    if known.get(key) == v:
                        continue
                    failures += 1
                    print(f'FAIL {case} [{mode}]: {writing} gives "{v}", '
                          f'{"assign" if "assign" in got else "call"} gives "{base}"')
                if not update and expected.get((case, mode)) != base:
                    failures += 1
                    print(f'FAIL {case} [{mode}]: verdict "{base}", expected.txt has '
                          f'"{expected.get((case, mode))}"')
            # What the three writings do when run, where all are accepted.
            if not run or '\n-- not run:' in text:
                continue
            got = {}
            for writing in WRITINGS:
                p = os.path.join(out, writing, case + '.iron')
                if write(text, writing) is None:
                    continue
                if verdict(ironc, p, ['--borrow-check=off']) not in ('ok',) and not verdict(ironc, p, ['--borrow-check=off']).startswith('W'):
                    got = {}
                    break
                got[writing] = outcome(ironc, p, os.path.join(out, writing, case + '.bin'))
            if not got:
                continue
            base = got.get('assign', got['call'])
            seen[(case, 'run')] = base
            for writing, v in got.items():
                if v == base:
                    continue
                key = (case, 'run', writing)
                used.add(key)
                if known.get(key) == v:
                    continue
                failures += 1
                print(f'FAIL {case} [run]: {writing} "{v}", '
                      f'{"assign" if "assign" in got else "call"} "{base}"')
            if not update and expected.get((case, 'run')) != base:
                failures += 1
                print(f'FAIL {case} [run]: "{base}", expected.txt has '
                      f'"{expected.get((case, "run"))}"')
    if not only:
        for key in known:
            if key not in used and (run or key[1] != 'run'):
                failures += 1
                print(f'FAIL differences.txt lists {key}, which no longer differs')
    if update and not only:
        with open(path, 'w') as f:
            for (case, mode), v in sorted(seen.items()):
                f.write(f'{case} | {mode} | {v}\n')
    print(f'{len(cases) if not only else len(only)} cases, {failures} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
