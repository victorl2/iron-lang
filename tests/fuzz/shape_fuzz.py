#!/usr/bin/env python3
"""Shape and operation fuzzer for ironc (#1194).

Generates well-typed programs that combine data shapes with operations
(shape_gen.py), builds and runs each one and checks it with these oracles:

  build     the program type-checks and compiles: a diagnostic (`reject`),
            C the C compiler refuses (`cc`) or a compiler crash (`ice`) is a
            failure
  memory    no leak, double free or invalid access under valgrind (Linux;
            --valgrind, the default when valgrind is installed) or
            AddressSanitizer (--asan RTDIR)
  drops     each object with a `drop` block is dropped exactly once per
            value made: the program prints `live 0` after each probe
  output    the printed values are those of the generator's model (`wrong`)
  parity    the same output and exit status with --no-optimize, --debug and
            --release as with the default build
  accept    each ill-typed variant (a written type changed so that the value
            no longer has it, or the annotation of a binding whose value has
            no complete type of its own left out, or an interface value
            copied without copy()) is rejected by `ironc check`; the second
            with E0229, the third with E0328

Failing programs are reduced (--reduce): first to the one probe that still
fails, then to a smaller program of the same operation at a lower type depth
when one fails the same way, then line by line and block by block. Failures
are grouped by a root-cause signature (kind, the normalized first error, the
operation), so the report lists distinct bugs with small reproducers.

    shape_fuzz.py run IRONC OUTDIR SEED COUNT [-j N] [--asan RTDIR | --no-valgrind]
                  [--no-parity] [--reduce] [--depth N] [--only OP,...]
    shape_fuzz.py --suite IRONC OUTDIR        (the fixed seeds ctest runs)
    shape_fuzz.py --regressions IRONC OUTDIR  (tests/fuzz/regressions/shapes)
    shape_fuzz.py --gen SEED [DEPTH]          (print one program and its output)

OUTDIR gets report.md (distinct failures, coverage), report.json,
coverage.json and fail/<signature>/ with the original and reduced programs.
With GITHUB_STEP_SUMMARY set, report.md is appended to it. Exit status 1
when any program fails, failures of open issues (KNOWN) aside; with
SF_NO_KNOWN set they fail too. --only limits the probes to some operations.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import shape_gen  # noqa: E402

REGRESSIONS = os.path.join(HERE, 'regressions', 'shapes')
PARITY = (('--no-optimize',), ('--debug', '--no-check-overflow'), ('--release',))
MAX_ALTS = 3

# Failures of open issues: (kind, regular expression on the signature or
# the detail, issue). A program failing this way is counted as known and
# does not fail the run; remove an entry when its issue is fixed.
KNOWN = [
]


def known_issue(res):
    if os.environ.get('SF_NO_KNOWN'):
        return None
    for kind, pat, issue in KNOWN:
        if res.kind == kind and (re.search(pat, res.sig) or re.search(pat, res.detail)):
            return issue
    return None


def timeout():
    return int(os.environ.get('SF_TIMEOUT', '60'))


def have_valgrind():
    return sys.platform.startswith('linux') and shutil.which('valgrind') is not None


# ----------------------------------------------------------- normalization

def norm(text):
    """A message with the program-specific parts taken out."""
    text = re.sub(r'\S+\.(iron|c|bin):\d+(:\d+)?', 'F', text)
    text = re.sub(r'0x[0-9a-fA-F]+', 'A', text)
    text = re.sub(r'\b(Iron_)?[A-Z][a-z]?\d+(m\d+)?\b', 'T', text)
    text = re.sub(r'\b(sh|mk|use|mkf|mv|Hd|G)_?[A-Za-z0-9_]*', 'fn', text)
    text = re.sub(r'_v\d+', '_v', text)
    text = re.sub(r'\d+', 'N', text)
    return re.sub(r'\s+', ' ', text).strip()[:160]


def build_failure(out, rc):
    """(kind, signature text, first error as printed) of a failed `ironc
    build`."""
    first = next((l for l in out.splitlines() if re.search(r'error', l)), '')
    k, sig = build_failure_sig(out, rc)
    return k, sig, first


def build_failure_sig(out, rc):
    if rc < 0 or rc >= 128 or re.search(r'internal error|Assertion|AddressSanitizer|'
                                         r'Segmentation|panicked', out):
        line = next((l for l in out.splitlines()
                     if re.search(r'internal|Assertion|ERROR|Segmentation|panicked', l)), '')
        return 'ice', norm(line) or f'rc {rc}'
    m = re.search(r'error\[(E\d{4})\]:?\s*(.*)', out)
    if m:
        return 'reject', m.group(1) + ' ' + norm(m.group(2))
    line = next((l for l in out.splitlines() if re.search(r'\berror:', l)), '')
    line = re.sub(r'^\S+:\d+:\d+:\s*', '', line)
    return 'cc', norm(line) or 'build failed'


def valgrind_sig(err):
    """The first error valgrind reports and the first frames of its stack in
    the program or the runtime."""
    lines = err.splitlines()
    for i, l in enumerate(lines):
        m = re.match(r'==\d+== (Invalid \w+( of size \d+)?|Conditional jump.*|'
                     r'Mismatched free.*|Use of uninitialised.*|\S+ bytes in \S+ blocks are '
                     r'definitely lost.*|.*Source and destination overlap.*)', l)
        if not m:
            continue
        head = re.sub(r'[\d,]+ bytes in [\d,]+ blocks are definitely', 'definitely', m.group(1))
        frames = []
        for f in lines[i + 1:i + 12]:
            fm = re.search(r'(?:at|by) 0x[0-9A-F]+: (\S+)', f)
            if fm and not fm.group(1).startswith(('malloc', 'calloc', 'realloc', 'free',
                                                   'operator', '_')):
                frames.append(norm(fm.group(1)))
            if len(frames) == 2:
                break
        return norm(head) + ' @ ' + ' < '.join(frames)
    return None


# -------------------------------------------------------------- build, run

def run_cmd(cmd, cwd=None, env=None, limit=None):
    try:
        r = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True,
                           encoding='utf-8', errors='replace', timeout=limit or timeout())
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return None, '', 'timeout'


def build(ironc, src, exe, flags=(), werror=False):
    """werror: the generated C must compile without a warning."""
    if os.path.exists(exe):
        os.remove(exe)
    env = None
    if werror:
        env = dict(os.environ)
        env['IRON_CC_FLAGS'] = (env.get('IRON_CC_FLAGS', '') + ' -Werror').strip()
    rc, out, err = run_cmd([ironc, 'build', '--borrow-check=off', *flags, src, '-o', exe], cwd=os.path.dirname(src),
                           env=env)
    if rc is None:
        return 'timeout', 'build timed out', ''
    if rc != 0 or not os.path.exists(exe):
        return build_failure(out + err, rc)
    return None


def compare(expected, got):
    """None when the model lines match; else (kind, detail, got line)."""
    lines = [l for l in got.splitlines() if not l.startswith('#')]
    for i, want in enumerate(expected):
        have = lines[i] if i < len(lines) else '<missing>'
        if have != want:
            kind = 'drops' if want == 'live 0' and have.startswith('live ') else 'wrong'
            return kind, f'line {i + 1}: expected {want!r} got {have!r}', have, i
    if len(lines) > len(expected):
        return 'wrong', f'extra output {lines[len(expected)]!r}', lines[len(expected)], \
            len(expected)
    return None


class Result:
    def __init__(self, kind='ok', detail='', sig='', line=None, probe=None, alt=None):
        self.kind = kind
        self.detail = detail
        self.sig = sig
        self.line = line      # the wrong output line, for the reducer
        self.probe = probe    # index of the failing probe, when known
        self.alt = alt        # (probe index, alt index) of an accepted variant

    def key(self):
        return (self.kind, self.sig)


def probe_of_line(g, probes, idx):
    n = 0
    for i, p in enumerate(probes):
        n += len(p.out) + 1
        if idx < n:
            return i
    return len(probes) - 1


def check(ironc, d, g, probes=None, mode='valgrind', rtlib=None, parity=True, alts=True,
          text=None, expected=None, outputs=True, werror=False):
    """Build and run one program (g's probes, or a given text) with every
    oracle. Returns a Result. werror: a C compiler warning fails the build."""
    probes = g.probes if probes is None and g is not None else probes
    d = os.path.abspath(d)  # child processes run inside this directory
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, 'prog.iron')
    exe = os.path.join(d, 'prog.bin')
    text = text if text is not None else g.render(probes)
    expected = expected if expected is not None else g.expected(probes)
    with open(src, 'w', encoding='utf-8') as f:
        f.write(text)
    with open(os.path.join(d, 'expected.txt'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(expected) + '\n')
    b = build(ironc, src, exe, werror=werror)
    if b:
        return Result(b[0], f'{b[1]}\n{b[2]}', b[1])
    env = dict(os.environ)
    cmd = [exe]
    if mode == 'valgrind':
        cmd = ['valgrind', '--quiet', '--leak-check=full', '--errors-for-leak-kinds=definite,indirect',
               '--error-exitcode=99', exe]
    rc, out, err = run_cmd(cmd, cwd=d, env=env, limit=timeout() * (4 if mode == 'valgrind' else 1))
    with open(os.path.join(d, 'got.txt'), 'w', encoding='utf-8') as f:
        f.write(out + ('\n-- stderr:\n' + err[:6000] if err else ''))
    if rc is None:
        return Result('timeout', 'run timed out', 'timeout')
    if mode == 'valgrind' and rc == 99:
        sig = valgrind_sig(err) or 'valgrind error'
        return Result('memory', err[:3000], sig)
    if rc != 0:
        line = next((l for l in err.splitlines() if l.strip() and not l.startswith('==')), '')
        return Result('crash', f'rc={rc}\n{err[:3000]}', f'rc {rc} {norm(line)}')
    c = compare(expected, out) if outputs else None
    if c:
        kind, detail, have, idx = c
        pi = probe_of_line(g, probes, idx) if g is not None and probes else None
        op = probes[pi].op if pi is not None else ''
        return Result(kind, detail, f'{op} {norm(detail) if kind == "wrong" else ""}'.strip(),
                      line=have, probe=pi)
    base = (rc, out)
    if mode == 'asan' and rtlib:
        import prog_fuzz
        aexe = os.path.join(d, 'prog_asan.bin')
        ab = prog_fuzz.asan_build(ironc, src, d, aexe, rtlib, 'asan')
        if ab.returncode != 0:
            return Result('cc', 'asan build: ' + (ab.stdout + ab.stderr)[:3000], 'asan build')
        env['ASAN_OPTIONS'] = 'detect_leaks=1:abort_on_error=0:exitcode=99:' \
                              'detect_stack_use_after_return=1'
        env['UBSAN_OPTIONS'] = 'print_stacktrace=1:halt_on_error=1'
        rc2, out2, err2 = run_cmd([aexe], cwd=d, env=env)
        if rc2 != 0 or 'Sanitizer' in err2:
            m = re.search(r'(ERROR: \w+Sanitizer: [\w-]+|SUMMARY: \w+Sanitizer: [\w-]+)', err2)
            fr = re.findall(r'#\d+ 0x[0-9a-f]+ in (\w+)', err2)
            fr = [x for x in fr if not x.startswith(('malloc', 'free', 'calloc', 'realloc', '__'))]
            return Result('memory', err2[:3000],
                          norm(m.group(1) if m else f'rc {rc2}') + ' @ ' + ' < '.join(
                              norm(x) for x in fr[:2]))
    if parity:
        for flags in PARITY:
            pexe = os.path.join(d, 'prog_p.bin')
            b = build(ironc, src, pexe, flags, werror=werror)
            if b:
                return Result(b[0], f'[{" ".join(flags)}] {b[1]}\n{b[2]}',
                              f'{" ".join(flags)} {b[1]}')
            rcp, outp, errp = run_cmd([pexe], cwd=d)
            if (rcp, outp) != base:
                diff = next((f'{x!r} vs {y!r}' for x, y in zip(out.splitlines(),
                                                             outp.splitlines()) if x != y),
                            f'rc {rc} vs {rcp}, {len(out.splitlines())} vs '
                            f'{len(outp.splitlines())} lines')
                return Result('parity', f'[{" ".join(flags)}] {diff}\n{errp[:1500]}',
                              ' '.join(flags))
    if alts and g is not None and probes:
        n = 0
        for pi, p in enumerate(probes):
            for ai, (_, _, what) in enumerate(p.alts):
                if n >= MAX_ALTS:
                    break
                n += 1
                asrc = os.path.join(d, f'alt_{pi}_{ai}.iron')
                with open(asrc, 'w', encoding='utf-8') as f:
                    f.write(g.render(probes, alt=(p, ai)))
                rca, outa, erra = run_cmd([ironc, 'check', '--borrow-check=off', asrc], cwd=d)
                msg = outa + erra
                if rca is None:
                    return Result('timeout', 'check of an ill-typed variant timed out',
                                  'check timeout')
                if rca < 0 or rca >= 128 or re.search(r'internal error|Assertion', msg):
                    return Result('ice', f'check of {asrc}: rc {rca}\n{msg[:2000]}',
                                  'check ' + build_failure(msg, rca)[1])
                if rca == 0 or 'error[E' not in msg or (
                        what == shape_gen.UNANNOTATED and 'error[E0229]' not in msg) or (
                        what == 'missing function return type' and 'error[E0177]' not in msg) or (
                        what == shape_gen.IMPLICIT_COPY and 'error[E0328]' not in msg):
                    return Result('accept', f'ill-typed variant accepted ({what}): {asrc}\n'
                                  + msg[:1000], what, alt=(pi, ai))
    return Result()


# ----------------------------------------------------------------- reducer

def blocks(lines):
    """Candidate deletions: (start, end) of each line and each line that opens
    a block together with its block, innermost and last first."""
    out = []
    for i in range(len(lines) - 1, -1, -1):
        if lines[i].rstrip().endswith('{'):
            depth, j = 0, i
            while j < len(lines):
                depth += lines[j].count('{') - lines[j].count('}')
                j += 1
                if depth <= 0:
                    break
            out.append((i, j))
        if lines[i].strip() not in ('}', '') and not lines[i].rstrip().endswith('{'):
            out.append((i, i + 1))
    return out


def same_failure(res, want):
    return res.kind == want.kind and res.sig == want.sig


def counters_intact(text):
    """Whether each object that counts its values still counts all of them:
    its init and copy add to `made` and its drop to `dropped`. (Deleting
    one of the three makes any program print `live` other than 0.)"""
    for m in re.finditer(r'^object \w+ \{\n(.*?)^\}', text, re.M | re.S):
        body = m.group(1)
        if ('made += 1' in body or 'dropped += 1' in body) and not (
                body.count('made += 1') >= 2 and 'dropped += 1' in body):
            return False
    return True


def text_predicate(ironc, base, want, mode, rtlib):
    """Whether a reduced text still fails the way `want` did. Candidates are
    tried in parallel, each in a directory of its own."""
    import itertools
    import threading
    counter = itertools.count()
    lock = threading.Lock()

    def pred(text):
        with lock:
            d = os.path.join(base, str(next(counter)))
        try:
            return pred_in(text, d)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def pred_in(text, d):
        if want.kind == 'wrong':
            src = os.path.join(d, 'prog.iron')
            os.makedirs(d, exist_ok=True)
            with open(src, 'w', encoding='utf-8') as f:
                f.write(text)
            exe = os.path.join(d, 'prog.bin')
            if build(ironc, src, exe):
                return False
            rc, out, _ = run_cmd([exe], cwd=d)
            return rc == 0 and want.line in out.splitlines()
        if want.kind == 'drops':
            if not counters_intact(text):
                return False
            src = os.path.join(d, 'prog.iron')
            os.makedirs(d, exist_ok=True)
            with open(src, 'w', encoding='utf-8') as f:
                f.write(text)
            exe = os.path.join(d, 'prog.bin')
            if build(ironc, src, exe):
                return False
            rc, out, _ = run_cmd([exe], cwd=d)
            return rc == 0 and any(l.startswith('live ') and l != 'live 0'
                                   for l in out.splitlines())
        r = check(ironc, d, None, [], mode, rtlib, parity=want.kind == 'parity' or want.sig.startswith('--'), alts=False,
                  text=text, expected=[], outputs=False)
        if want.kind in ('wrong', 'drops'):
            return False
        return r.kind == want.kind and r.sig == want.sig
    return pred


def reduce_text(text, pred, jobs=4, log=None):
    """Delete lines and blocks (last first) while pred holds; repeat until
    nothing more can go."""
    lines = text.rstrip('\n').split('\n')
    pool = ThreadPoolExecutor(jobs)
    changed = True
    while changed:
        changed = False
        cands = blocks(lines)
        k = 0
        while k < len(cands):
            batch = cands[k:k + jobs]
            texts = ['\n'.join(lines[:s] + lines[e:]) + '\n' for s, e in batch]
            oks = list(pool.map(pred, texts))
            hit = next((i for i, ok in enumerate(oks) if ok), None)
            if hit is None:
                k += jobs
                continue
            s, e = batch[hit]
            lines = lines[:s] + lines[e:]
            changed = True
            if log:
                log(f'  {len(lines)} lines')
            # go on with the candidates before the deleted lines
            cands = blocks(lines)
            k = next((i for i, (s2, _) in enumerate(cands) if s2 < s), len(cands))
    pool.shutdown()
    out = []
    for l in lines:
        if l.strip() or (out and out[-1].strip()):
            out.append(l)
    return '\n'.join(out).strip('\n') + '\n'


def reduce_failure(ironc, d, seed, depth, res, mode, rtlib, jobs=4, log=print):
    """Shrink a failing program. Returns (text, expected lines or None, Result)."""
    g = shape_gen.generate(seed, depth)
    want = res
    parity = res.kind == 'parity'
    probes = g.probes
    # 1. the single probe that fails the same way
    if res.kind == 'accept':
        pi, ai = res.alt
        probes = [g.probes[pi]]
        r = check(ironc, os.path.join(d, 'one'), g, probes, mode, rtlib, parity=False)
        if r.kind == 'accept':
            want = r
    else:
        for p in ([g.probes[res.probe]] if res.probe is not None else []) + g.probes:
            r = check(ironc, os.path.join(d, 'one'), g, [p], mode, rtlib, parity=parity,
                      alts=False)
            if r.kind == res.kind and (r.kind not in ('cc', 'reject', 'ice', 'memory')
                                       or r.sig == res.sig):
                probes, want = [p], r
                break
    # 2. the same operation at a lower type depth
    op = probes[0].op if len(probes) == 1 else None
    best = (len(g.render(probes)), g, probes, want)
    if op and res.kind != 'accept':
        for dd in range(1, depth):
            for s in range(12):
                try:
                    g2 = shape_gen.generate(f'{seed}-r{s}', dd, nprobes=1, only=(op,))
                except RuntimeError:
                    continue
                if len(g2.render()) >= best[0]:
                    continue
                r = check(ironc, os.path.join(d, 'depth'), g2, None, mode, rtlib, parity=parity,
                          alts=False)
                if r.kind == want.kind and r.sig == want.sig:
                    best = (len(g2.render()), g2, g2.probes, r)
            if best[1] is not g:
                break
    _, g, probes, want = best
    log(f'  reduced to probe {probes[0].name if len(probes) == 1 else "*"} '
        f'({probes[0].op if len(probes) == 1 else ""}), {len(g.render(probes).splitlines())} lines')
    if want.kind == 'accept':
        pi, ai = want.alt
        text = g.render(probes, alt=(probes[pi], ai))
        return text, None, want, g.render(probes), g.expected(probes)
    # 3. lines and blocks
    text = g.render(probes)
    pred = text_predicate(ironc, os.path.join(d, 'text'), want, mode, rtlib)
    if pred(text):
        text = reduce_text(text, pred, jobs)
    return text, g.expected(probes), want, None, None


# ------------------------------------------------------------------ driver

def _job(a):
    ironc, outdir, seed, depth, mode, rtlib, parity = a
    d = os.path.join(outdir, 'work', str(seed))
    try:
        g = shape_gen.generate(seed, depth)
    except RuntimeError as e:
        return seed, None, Result('nogen', str(e), 'nogen')
    res = check(ironc, d, g, None, mode, rtlib, parity)
    cov = [(p.op, sorted(p.shapes(g))) for p in g.probes]
    if res.kind == 'ok':
        shutil.rmtree(d, ignore_errors=True)
    return seed, cov, res


def coverage_table(cov):
    """Markdown: for each (shape, operation), programs generated / exercised."""
    lines = ['| shape | ' + ' | '.join(shape_gen.OPS) + ' |',
             '|---|' + '---|' * len(shape_gen.OPS)]
    for s in shape_gen.SHAPES:
        row = []
        for o in shape_gen.OPS:
            g, e = cov.get(f'{s} {o}', (0, 0))
            row.append(f'{e}/{g}' if g else '-')
        lines.append(f'| {s} | ' + ' | '.join(row) + ' |')
    gaps = [f'{s} x {o}' for s in shape_gen.SHAPES for o in shape_gen.OPS
            if (shape_gen.ONLY is None or o in shape_gen.ONLY) and
            cov.get(f'{s} {o}', (0, 0))[1] == 0]
    return lines, gaps


def run(ironc, outdir, seeds, jobs, mode, rtlib, parity, reduce, depth=3, quiet=False):
    os.makedirs(outdir, exist_ok=True)
    work = [(ironc, outdir, s, depth, mode, rtlib, parity) for s in seeds]
    ex = ProcessPoolExecutor(jobs) if jobs > 1 else None
    results = ex.map(_job, work, chunksize=1) if ex else map(_job, work)
    cov = {}
    groups = {}
    counts = {}
    known = {}
    n = 0
    for seed, pcov, res in results:
        n += 1
        counts[res.kind] = counts.get(res.kind, 0) + 1
        built = res.kind not in ('nogen', 'reject', 'cc', 'ice', 'timeout')
        for op, shapes in pcov or ():
            for s in shapes:
                c = cov.setdefault(f'{s} {op}', [0, 0])
                c[0] += 1
                c[1] += built
        if res.kind in ('ok',):
            if not quiet:
                print(f'seed {seed}: ok', flush=True)
            continue
        issue = known_issue(res)
        if issue:
            known[issue] = known.get(issue, 0) + 1
            print(f'seed {seed}: known #{issue} ({res.kind} {res.sig})', flush=True)
            continue
        print(f'seed {seed}: {res.kind.upper()} {res.sig}\n'
              + '\n'.join('    ' + l for l in res.detail.splitlines()[:12]), flush=True)
        groups.setdefault(res.key(), []).append(seed)
        if n % 200 == 0:
            print(f'-- {n} programs: ' + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())),
                  flush=True)
    if ex:
        ex.shutdown()
    # reduce one program per signature
    report = []
    for key, sds in sorted(groups.items(), key=lambda kv: -len(kv[1])):
        kind, sig = key
        tag = hashlib.sha1(f'{kind} {sig}'.encode()).hexdigest()[:10]
        fd = os.path.join(outdir, 'fail', f'{kind}_{tag}')
        os.makedirs(fd, exist_ok=True)
        seed = sds[0]
        src = os.path.join(outdir, 'work', str(seed))
        for fn in ('prog.iron', 'expected.txt', 'got.txt'):
            if os.path.exists(os.path.join(src, fn)):
                shutil.copy(os.path.join(src, fn), os.path.join(fd, 'orig_' + fn))
        entry = {'kind': kind, 'signature': sig, 'seeds': sds[:50], 'count': len(sds),
                 'dir': fd}
        if reduce and kind not in ('nogen', 'timeout'):
            print(f'reducing {kind} {sig} (seed {seed})', flush=True)
            g = shape_gen.generate(seed, depth)
            res = check(ironc, os.path.join(fd, 'r0'), g, None, mode, rtlib, parity)
            if res.kind == kind:
                try:
                    text, exp, want, okprog, okexp = reduce_failure(
                        ironc, os.path.join(fd, 'r'), seed, depth, res, mode, rtlib,
                        jobs=max(2, jobs // 2))
                    with open(os.path.join(fd, 'reduced.iron'), 'w', encoding='utf-8') as f:
                        f.write(text)
                    if exp is not None:
                        with open(os.path.join(fd, 'reduced.expected'), 'w') as f:
                            f.write('\n'.join(exp) + '\n')
                    if okprog:
                        with open(os.path.join(fd, 'well_typed.iron'), 'w') as f:
                            f.write(okprog)
                    entry['reduced'] = text
                    entry['reduced_signature'] = want.sig
                except Exception as e:  # keep going: the original is kept
                    entry['reduce_error'] = repr(e)
            shutil.rmtree(os.path.join(fd, 'r'), ignore_errors=True)
            shutil.rmtree(os.path.join(fd, 'r0'), ignore_errors=True)
        report.append(entry)
    shutil.rmtree(os.path.join(outdir, 'work'), ignore_errors=True)
    covtab, gaps = coverage_table(cov)
    md = [f'### Shape and operation fuzzing (seeds {seeds[0]} to {seeds[-1]})', '',
          f'{n} programs: ' + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())), '']
    if known:
        md += ['Failures of open issues: ' + ', '.join(f'#{i} ({c})' for i, c in
                                                    sorted(known.items())), '']
    if report:
        md += [f'**{len(report)} distinct failures**', '']
        for e in report:
            md.append(f'- `{e["kind"]}` {e["signature"]}: {e["count"]} programs '
                      f'(seeds {", ".join(map(str, e["seeds"][:5]))})')
            if e.get('reduced'):
                md += ['', '  ```iron'] + ['  ' + l for l in e['reduced'].splitlines()] + \
                      ['  ```', '']
    md += ['', 'Coverage, programs exercised / generated per shape and operation:', ''] + covtab
    if gaps:
        md += ['', 'Never exercised: ' + ', '.join(gaps)]
    with open(os.path.join(outdir, 'report.md'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(md) + '\n')
    with open(os.path.join(outdir, 'report.json'), 'w', encoding='utf-8') as f:
        json.dump({'counts': counts, 'failures': report}, f, indent=1)
    with open(os.path.join(outdir, 'coverage.json'), 'w', encoding='utf-8') as f:
        json.dump(cov, f, indent=1, sort_keys=True)
    step = os.environ.get('GITHUB_STEP_SUMMARY')
    if step:
        with open(step, 'a', encoding='utf-8') as f:
            f.write('\n'.join(md) + '\n')
    print('\n'.join(md[:3 + 2 * len(report) + 2]), flush=True)
    bad = sum(len(s) for (k, _), s in groups.items() if k != 'nogen')
    return bad, report


# ------------------------------------------------------------- regressions

def regressions(ironc, outdir, mode):
    """Every stored regression: NAME.iron with NAME.expected builds with each
    pipeline, prints NAME.expected and is clean under valgrind;
    NAME.reject.iron must be rejected by `ironc check`."""
    bad = 0
    names = sorted(f for f in os.listdir(REGRESSIONS) if f.endswith('.iron'))
    for fn in names:
        src = os.path.join(REGRESSIONS, fn)
        d = os.path.join(outdir, fn[:-5])
        os.makedirs(d, exist_ok=True)
        if fn.endswith('.reject.iron'):
            rc, out, err = run_cmd([ironc, 'check', '--borrow-check=off', src], cwd=d)
            ok = rc is not None and 0 < rc < 128 and 'error[E' in out + err
            print(f'{fn}: {"ok" if ok else "FAIL (accepted or crashed)"}')
            bad += not ok
            continue
        with open(src[:-5] + '.expected', encoding='utf-8') as f:
            expected = f.read().splitlines()
        with open(src, encoding='utf-8') as f:
            text = f.read()
        r = check(ironc, d, None, [], mode, None, parity=True, alts=False, text=text,
                  expected=[l for l in expected if not l.startswith('#')], werror=True)
        print(f'{fn}: {"ok" if r.kind == "ok" else r.kind.upper() + " " + r.detail[:500]}')
        bad += r.kind != 'ok'
    return bad


# The fixed seeds ctest runs (under a minute with -j4 and the C object cache).
SUITE = range(1, 61)


def main(argv):
    if argv and argv[0] == '--gen':
        g = shape_gen.generate(int(argv[1]) if argv[1].isdigit() else argv[1],
                               int(argv[2]) if len(argv) > 2 else 3)
        print(g.render(), end='')
        print('-- expected:')
        print('\n'.join(g.expected()))
        for p in g.probes:
            for where, text, what in p.alts:
                print(f'-- ill-typed variant of {p.name} ({what}): {text}')
        return 0
    mode = 'valgrind' if have_valgrind() else 'plain'
    if argv and argv[0] == '--suite':
        ironc, outdir = os.path.abspath(argv[1]), argv[2]
        bad, _ = run(ironc, outdir, list(SUITE), min(4, os.cpu_count() or 1), mode, None,
                     True, False, quiet=True)
        # A bound tuple containing an interface must be copied each time it
        # is destructured. Keep both the working program and its E0328 variant.
        g = shape_gen.generate(11, nprobes=1, only=('destructure',))
        if not any(what == shape_gen.IMPLICIT_COPY for p in g.probes for _, _, what in p.alts):
            print('missing implicit tuple copy regression', file=sys.stderr)
            return 1
        result = check(ironc, os.path.relpath(os.path.join(outdir, 'tuple_iface')), g, mode=mode)
        if result.kind != 'ok':
            print(result.detail, file=sys.stderr)
            return 1
        return 1 if bad else 0
    if argv and argv[0] == '--regressions':
        return 1 if regressions(os.path.abspath(argv[1]), argv[2], mode) else 0
    if not argv or argv[0] != 'run':
        print(__doc__)
        return 2
    args, jobs, rtlib, parity, reduce, depth = [], 1, None, True, False, 3
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1])
            i += 1
        elif a.startswith('-j') and a[2:].isdigit():
            jobs = int(a[2:])
        elif a == '--asan':
            import prog_fuzz
            mode, rtlib = 'asan', prog_fuzz.build_asan_rt(argv[i + 1], 'asan')
            i += 1
        elif a == '--no-valgrind':
            mode = 'plain'
        elif a == '--no-parity':
            parity = False
        elif a == '--reduce':
            reduce = True
        elif a == '--depth':
            depth = int(argv[i + 1])
            i += 1
        elif a == '--only':
            shape_gen.ONLY = tuple(argv[i + 1].split(','))
            bad_ops = set(shape_gen.ONLY) - set(shape_gen.OPS)
            if bad_ops:
                print(f'unknown operations: {", ".join(sorted(bad_ops))}', file=sys.stderr)
                return 2
            i += 1
        else:
            args.append(a)
        i += 1
    ironc, outdir, seed, count = os.path.abspath(args[0]), args[1], int(args[2]), int(args[3])
    bad, _ = run(ironc, outdir, list(range(seed, seed + count)), jobs, mode, rtlib, parity,
                 reduce, depth, quiet=count > 20)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
