#!/usr/bin/env python3
"""Builds and runs the leak programs of leak_gen.py (#1785).

    leak_run.py IRONC OUTDIR [--quick | --nightly] [--kinds A,B,...]
                [--seeds FIRST..LAST] [--iters N] [--valgrind-iters N]
                [--no-valgrind] [--each] [-j N]
    leak_run.py IRONC OUTDIR --suite-part K/N
    leak_run.py IRONC OUTDIR --self-test

For every program:

  1. it must compile: the generator only writes what the manual allows;
  2. a native run of ITERS iterations over all scenarios must print equal
     `made` and `dropped` counts (every object with a `drop` block was
     destroyed exactly once) and its resident memory after the last
     iteration must be within the allowance of what it was after a quarter
     of them (a program that cannot read its own resident memory, which
     is every system but Linux, asks this runner for it: see `asked`);
  3. a run under valgrind (when installed) must end with no block lost and
     no memory error.

When a run of all scenarios fails, each scenario is run alone to name the
ones that fail. `--each` runs every scenario alone from the start, which is
what to use when measuring one kind closely.

--self-test builds the program that leaks on purpose and fails unless every
            one of its scenarios is reported, by resident memory and by
            valgrind: a runner that reports nothing proves nothing.
--quick     the kinds of `leak_gen.py --quick-list`, few iterations: fits
            the quick subset. Resident memory cannot show a small leak in a
            run this short; the counts and valgrind do.
--suite     every fixed program and every module program, 2000 iterations
            and a run under valgrind: what the full test suite runs.
--modules   the programs of leak_modules.py (files, sockets, HTTP, TLS,
            WebSocket, JSON, time, ml on the CPU). One that lacks what it
            needs (openssl for the certificate, the ml backend) is skipped
            and named.
--nightly   every fixed kind and 40 random ones, 200000 iterations each
            (several million create, use, store, replace and drop steps per
            scenario family), valgrind on a short run of each.

Exit status 0 when everything passed, 1 otherwise. A line starting with
FAIL names the program, the scenario when known, and what was seen.
"""
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import leak_gen  # noqa: E402
import leak_modules  # noqa: E402

PAGE = os.sysconf('SC_PAGE_SIZE') if hasattr(os, 'sysconf') else 4096

# Resident memory may differ by this much between the two checkpoints
# without a leak: the allocator keeps freed pages, a thread's stack and
# arena stay mapped after its first use. Measured on the fixed kinds at
# 200000 iterations the difference stays under 300 KB; the smallest leak
# (16 bytes an iteration over 150000 iterations) is 2.4 MB.
RSS_ALLOWANCE = 1024 * 1024

# The longest one run may take. It ends a hang and nothing else, so it is
# several times what the longest run takes: at the nightly size the
# websocket and tls programs take 26 and 30 minutes here from compiling to
# the end of valgrind, and a hosted runner is slower.
RUN_LIMIT = 7200
TIMED_OUT = '(timed out after'

LINE = re.compile(r'LEAKRUN iters=(\d+) early=(-?\d+) late=(-?\d+) made=(\d+) dropped=(\d+) acc=(-?\d+)')


ENV = dict(os.environ)
# The ml program is "ml on the CPU". On a machine with an NVIDIA driver the
# compiler selects the CUDA package by itself, and the program is then
# linked with libtorch_cuda.so, whose static initialiser loses 24 bytes
# under valgrind (CachingHostAllocator.cpp): the run of all scenarios
# failed, every scenario was run alone, each a few minutes of valgrind
# loading the CUDA libraries, and the test stopped at its time limit
# (#1780). A machine without the cpu package skips the program, as a
# machine without any package does.
ENV.setdefault('IRON_ML_BACKEND', 'cpu')


def sh(cmd, timeout):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           stdin=subprocess.DEVNULL, timeout=timeout, env=ENV)
        return p.returncode, p.stdout.decode('utf-8', 'replace'), p.stderr.decode('utf-8', 'replace')
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b'').decode('utf-8', 'replace')
        err = (e.stderr or b'').decode('utf-8', 'replace')
        return -999, out, err + '\n(timed out after %ds)' % timeout


# A program reads its resident memory in /proc/self/statm, which is Linux.
# Where there is no such file (macOS) it printed -1 twice and the growth was
# not looked at: the leaks without a `drop` block could not be seen there,
# and the self-test said so (#2243). Such a program now asks whoever started
# it: with LEAK_RSS=ask in its environment it writes the line `LEAKRSS?` and
# reads the answer, a number of pages, from its input. The answer is what
# `ps` says of the process at that moment, the same number Linux has in
# statm. LEAK_RSS=ask-only makes a program ask without trying the file;
# IRON_LEAK_RSS=ask-only makes this runner start them that way, which is how
# the asking is tested on Linux (test_leak_rss_asked).
RSS_QUESTION = 'LEAKRSS?'
RSS_MODE = 'ask-only' if os.environ.get('IRON_LEAK_RSS', '') == 'ask-only' else 'ask'


def resident_pages(pid):
    """The resident memory of a process in pages, -1 when ps does not say."""
    try:
        p = subprocess.run(['ps', '-o', 'rss=', '-p', str(pid)], stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, timeout=60)
        return int(p.stdout.decode().strip()) * 1024 // PAGE
    except (OSError, ValueError, subprocess.SubprocessError):
        return -1


def asked(cmd, timeout):
    """sh() for a native run, answering the program when it asks for its
    resident memory."""
    env = dict(ENV)
    env['LEAK_RSS'] = RSS_MODE
    with tempfile.TemporaryFile() as ferr:
        try:
            p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                 stderr=ferr, env=env)
        except OSError as e:
            return -998, '', str(e)
        timer = threading.Timer(timeout, p.kill)
        timer.start()
        lines = []
        try:
            # Ends when the program closes its output: at its end, or
            # when the timer killed it.
            for raw in p.stdout:
                line = raw.decode('utf-8', 'replace')
                if line.strip() == RSS_QUESTION:
                    try:
                        p.stdin.write(b'%d\n' % resident_pages(p.pid))
                        p.stdin.flush()
                    except OSError:
                        pass
                else:
                    lines.append(line)
            try:
                p.stdin.close()
            except OSError:
                pass
            rc = p.wait()
        finally:
            timed_out = not timer.is_alive()
            timer.cancel()
            p.stdout.close()
        ferr.seek(0)
        err = ferr.read().decode('utf-8', 'replace')
    if timed_out:
        return -999, ''.join(lines), err + '\n(timed out after %ds)' % timeout
    return rc, ''.join(lines), err


def native(binary, iters, which, confirm=True):
    """Problems of one native run, as a list of texts."""
    cmd = [binary, str(iters)] + ([str(which)] if which is not None else [])
    rc, out, err = asked(cmd, RUN_LIMIT)
    m = LINE.search(out)
    if rc != 0 or not m:
        return ['exit status %d: %s' % (rc, (err or out).strip()[-600:])]
    skip = re.search(r'^LEAKSKIP (.*)$', out, re.M)
    if skip:
        # The program could not get what its scenarios need (a port, a
        # certificate) and did nothing: that is not a pass.
        return ['SKIP ' + skip.group(1)]
    _, early, late, made, dropped, _ = (int(x) for x in m.groups())
    problems = []
    if made != dropped:
        problems.append('%d objects made, %d dropped' % (made, dropped))
    if early >= 0 and late >= 0:
        grown = (late - early) * PAGE
        if grown > RSS_ALLOWANCE:
            # A leak grows with the number of iterations. Memory that the
            # allocator keeps after frees from other threads steps up and
            # stops (#1785: 38 bytes an iteration over 30000 unawaited
            # tasks, 2.7 over 400000), so the run is repeated twice as
            # long: a leak has by then grown about twice as much again.
            if confirm:
                again = native(binary, iters * 2, which, confirm=False)
                more = [x for x in again if isinstance(x, tuple)]
                if not more or more[0][1] < grown * 3 // 2:
                    return problems
            per = grown / max(1, iters - iters // 4)
            text = ('resident memory grew %d KB between iteration %d and %d (%.1f bytes an iteration)'
                    % (grown // 1024, iters // 4, iters, per))
            problems.append(text if confirm else (text, grown))
    return problems


def valgrind(binary, iters, which):
    cmd = ['valgrind', '-q', '--leak-check=full', '--show-leak-kinds=definite,indirect',
           '--errors-for-leak-kinds=definite,indirect', '--error-exitcode=97',
           '--num-callers=12', binary, str(iters)] + ([str(which)] if which is not None else [])
    rc, out, err = sh(cmd, RUN_LIMIT)
    if rc == 0 and LINE.search(out):
        return []
    lost = re.findall(r'[\d,]+ (?:\([^)]*\) )?bytes in [\d,]+ blocks are (?:definitely|indirectly) lost.*', err)
    first = re.search(r'==\d+== (Invalid|Conditional|Use of|Mismatched|Invalid free|Process terminating).*', err)
    what = []
    if lost:
        what.append('valgrind: ' + '; '.join(x.split(' in loss record')[0] for x in lost[:3]))
        frames = re.findall(r'(?:by|at) 0x[0-9A-F]+: (\w+)', err)
        if frames:
            what.append('allocated through ' + ' < '.join(frames[:6]))
    if first:
        what.append('valgrind: ' + first.group(0).split('== ', 1)[1])
    if not what:
        what.append('valgrind run: exit status %d: %s' % (rc, (err or out).strip()[-400:]))
    return what


def one_program(ironc, outdir, name, iters, viters, use_valgrind, each):
    """(name, list of failure lines)."""
    fails = []
    if name in leak_modules.MODS:
        # A round of a module program is a file written and read back or a
        # connection made and closed: a tenth of the rounds takes as long.
        # (Less for a program whose round is slow for a filed reason.)
        text, manifest = leak_modules.program(name)
        iters = max(64, iters // 10 // manifest.get('rounds_divisor', 1))
        missing = leak_modules.prepare(name, ENV['LEAK_TMP'])
        if missing is None and 'ml' in manifest['needs'] and not ml_installed(ironc):
            missing = 'the ml backend is not installed (ironc ml status)'
        if missing:
            return name, ['SKIP %s: %s' % (name, missing)]
    else:
        text, manifest = leak_gen.program_by_name(name)
    src = os.path.join(outdir, name + '.iron')
    binary = os.path.join(outdir, name)
    with open(src, 'w') as f:
        f.write(text)
    # (Correct programs the checker refuses are among them: `try` on a
    # Result that can hold an interface value, #2062.)
    rc, out, err = sh([ironc, 'build', '--borrow-check=off', src, '-o', binary], 1200)
    if rc != 0 or not os.path.exists(binary):
        errors = re.findall(r'^error.*$', out + err, re.M)
        return name, ['FAIL %s: does not compile: %s' % (name, ' | '.join(errors[:4]) or (out + err)[-400:])]
    scen = manifest['scenarios']

    def alone(check):
        found = False
        for s in scen:
            p = check(s)
            if p:
                found = True
                fails.append('FAIL %s scenario %s (%d): %s' % (shown(name), s['name'], s['index'], '; '.join(p)))
        return found

    def n_for(s, n):
        return max(8, n // manifest['fast_per_slow']) if s['slow'] else n

    if each:
        alone(lambda s: native(binary, n_for(s, iters), s['index']))
    else:
        p = native(binary, iters, None)
        if p and p[0].startswith('SKIP '):
            return name, ['SKIP %s: %s' % (name, p[0][5:])]
        if p:
            # Said at once: naming the scenarios can take as long as the
            # run did for each of them, and a job that is stopped during
            # it must still show what was found.
            print('note %s failed with all scenarios together (%s): running each scenario alone to name it'
                  % (shown(name), '; '.join(p)))
            sys.stdout.flush()
            # Name the scenarios. A count that is off shows in few
            # iterations; growth needs the whole run. A run that did not
            # end is named with short runs: the wait that never ends is
            # there from the first rounds.
            alone_iters = max(8, iters // 50) if TIMED_OUT in p[0] else iters
            if not alone(lambda s: native(binary, n_for(s, alone_iters), s['index'])):
                fails.append('FAIL %s (all scenarios together): %s' % (shown(name), '; '.join(p)))
    if use_valgrind:
        if each:
            alone(lambda s: valgrind(binary, n_for(s, viters * 4), s['index']))
        else:
            p = valgrind(binary, viters, None)
            if p:
                if not alone(lambda s: valgrind(binary, 8, s['index'])):
                    fails.append('FAIL %s (all scenarios together): %s' % (shown(name), '; '.join(p)))
    if not fails:
        for path in (src, binary):
            try:
                os.remove(path)
            except OSError:
                pass
    return name, fails


_ml = []


def ml_installed(ironc):
    if not _ml:
        rc, out, err = sh([ironc, 'ml', 'status'], 300)
        # ("selected: cpu (...), installed": the line of a backend that is
        # not there ends "not installed: the next build that imports ml
        # installs it", which the pattern took for installed until #2243, so
        # on macOS the program was built, the download failed and the test
        # with it.)
        _ml.append(rc == 0 and re.search(r'^selected: .*, installed$', out + err, re.M) is not None)
    return _ml[0]


def shown(name):
    if name.startswith('seed'):
        return '%s (%s)' % (name, leak_gen.random_kind(int(name[4:])).id)
    return name


def self_test(ironc, outdir, use_valgrind):
    """The program that leaks on purpose: every scenario must be reported."""
    name = leak_gen.SELFTEST
    _, manifest = leak_gen.program_by_name(name)
    _, fails = one_program(ironc, outdir, name, 40000, 24, use_valgrind, True)
    ok = True
    # What names no scenario (the program does not compile, a run that
    # failed before it printed its line) is the reason for every MISSED
    # below: shown, or the self-test hides why it failed.
    for f in fails:
        if not any('scenario %s ' % s['name'] in f for s in manifest['scenarios']):
            print(f)
            ok = False
    for s in manifest['scenarios']:
        mine = [f for f in fails if 'scenario %s ' % s['name'] in f]
        by_rss = any('resident memory grew' in f for f in mine)
        by_count = any('objects made' in f for f in mine)
        by_valgrind = any('valgrind' in f for f in mine)
        seen = by_rss and (by_valgrind or not use_valgrind)
        if s['name'] == 'drop_never_runs':
            seen = seen and by_count
        print('%s self-test scenario %s: resident memory %s, valgrind %s%s'
              % ('ok  ' if seen else 'FAIL', s['name'], 'reported' if by_rss else 'MISSED',
                 ('reported' if by_valgrind else 'MISSED') if use_valgrind else 'not run',
                 ', drop count reported' if by_count else ''))
        ok = ok and seen
    return ok


def suite_names():
    return list(dict.fromkeys(leak_gen.feature_names() + leak_gen.FIXED + leak_modules.MODULES))


def suite_part(spec):
    # Round robin spreads the more expensive module programs over the parts.
    index, count = map(int, spec.split('/'))
    names = suite_names()
    if not 1 <= index <= count <= len(names):
        raise ValueError('invalid leak suite part ' + spec)
    return names[index - 1::count]


def main(argv):
    if len(argv) < 2 or argv[0] in ('-h', '--help'):
        print(__doc__)
        return 2
    ironc = os.path.abspath(argv[0])
    outdir = os.path.abspath(argv[1])
    rest = argv[2:]
    names = []
    seeds = []
    iters, viters, jobs = 20000, 24, 4
    use_valgrind = shutil.which('valgrind') is not None
    each = False
    want_self_test = False
    i = 0
    while i < len(rest):
        a = rest[i]
        if a == '--quick':
            names += leak_gen.QUICK
            iters, viters = 3000, 12
        elif a in ('--suite', '--suite-part'):
            if a == '--suite-part':
                i += 1
                names += suite_part(rest[i])
            else:
                names += suite_names()
            iters, viters = 2000, 24
        elif a == '--modules':
            names += leak_modules.MODULES
            iters, viters = 2000, 24
        elif a == '--nightly':
            names += leak_gen.feature_names() + leak_gen.FIXED + leak_modules.MODULES
            seeds += list(range(1, 41))
            iters, viters = 200000, 24
        elif a == '--kinds':
            i += 1
            names += rest[i].split(',')
        elif a == '--seeds':
            i += 1
            lo, hi = rest[i].split('..')
            seeds += list(range(int(lo), int(hi) + 1))
        elif a == '--iters':
            i += 1
            iters = int(rest[i])
        elif a == '--valgrind-iters':
            i += 1
            viters = int(rest[i])
        elif a == '--self-test':
            want_self_test = True
        elif a == '--no-valgrind':
            use_valgrind = False
        elif a == '--each':
            each = True
        elif a == '-j':
            i += 1
            jobs = int(rest[i])
        else:
            print('unknown argument %s' % a)
            return 2
        i += 1
    os.makedirs(outdir, exist_ok=True)
    if want_self_test:
        if not self_test(ironc, outdir, use_valgrind):
            print('leak_run: the self-test FAILED: a leak written on purpose was not reported')
            return 1
        if not names and not seeds:
            print('leak_run self-test OK')
            return 0
    if not names and not seeds:
        names = leak_gen.feature_names() + leak_gen.FIXED
    os.makedirs(outdir, exist_ok=True)
    work = []
    for n in names + ['seed%d' % s for s in seeds]:
        if n not in work:
            work.append(n)
    ENV['LEAK_TMP'] = os.path.join(outdir, 'tmp')
    os.makedirs(ENV['LEAK_TMP'], exist_ok=True)
    # The programs that use the network run one at a time, after the
    # others: two of them at once compete for loopback ports, and a
    # listener that finds none skips its scenarios.
    def uses_net(n):
        return n in leak_modules.MODS and 'net' in leak_modules.MODS[n].needs

    def report(result):
        name, fails = result
        if fails and fails[0].startswith('SKIP'):
            print(fails[0])
        elif fails:
            print('\n'.join(fails))
        else:
            print('ok   %s' % shown(name))
        sys.stdout.flush()
        return (1 if fails and not fails[0].startswith('SKIP') else 0,
                1 if fails and fails[0].startswith('SKIP') else 0)

    counts = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futs = [pool.submit(one_program, ironc, outdir, n, iters, viters, use_valgrind, each)
                for n in work if not uses_net(n)]
        counts += [report(f.result()) for f in futs]
    for n in work:
        if uses_net(n):
            counts.append(report(one_program(ironc, outdir, n, iters, viters, use_valgrind, each)))
    failed = sum(c[0] for c in counts)
    skipped = sum(c[1] for c in counts)
    if skipped:
        print('leak_run: skipped %d programs, which checked nothing here' % skipped)
    how = 'valgrind' if use_valgrind else 'no valgrind here: resident memory and drop counts only'
    if failed:
        print('leak_run: %d of %d programs FAILED (%d iterations, %s)' % (failed, len(work), iters, how))
        return 1
    print('leak_run OK: %d programs, %d iterations each (a tenth for the module programs), %s' % (len(work), iters, how))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
