#!/usr/bin/env python3
"""Differential program fuzzer for ironc.

Generates whole random programs in one of several areas, runs each one in
a Python model of Iron's semantics (pf_lang.py, written from the manual)
to get the expected output, compiles it with ironc and compares. With
--valgrind or --asan the program also runs under a memory checker, and a
leak or memory error is a failure like a wrong line.

Areas:
    stmt      control flow, functions, var parameters, recursion, enums, defer
    coll      lists, maps, sets and strings
    obj       objects, methods, copy and drop order, rc and weak rc, defer
    closure   lambdas capturing val and var, closures stored and called later
    conc      spawn / await, Mutex, RWLock, channels, parallel for, rc shared
              between threads (outputs deterministic by construction)
    arena     arena allocation, `in` blocks, save / restore / reset, arenas
              passed to functions, owning fields (W0605), stale pointers
    num       every integer width, Float and Float32: arithmetic, conversions,
              shifts, compound assignments, float text; widths mixed (errors)
    generic   generic objects, enums and functions, constraints, Map and Set
              with generic keys, instances of instances, rc type arguments
    ptr       checked pointers, mutable parameters, `?*T`, heap with defer free, Box and
              unchecked pointers; stale reads (panics) and rejected forms
    comptime  functions evaluated with comptime and called at run time; the
              constructs comptime leaves out (E0231)
    numedge   NaN, infinities, signed zeros, huge and subnormal floats, float
              to integer conversion, overflow, shift counts, division by zero
    strcoll   String methods on empty, multi-byte and zero-byte strings, out of
              range positions, parsing; list, Map and Set edge cases
    genedge   constraints, generic copy / drop / nocopy, recursive generic
              enums, lists and maps as type arguments, deep instances
    ptredge   pointer fields, pointers across frames and closures, heap and
              global pointers, unchecked pointers; dangling and stale pointer panics
    ptrlife   pointer lifetimes: pointers to locals of blocks, loop iterations
              and frames (deep recursion included), heap, arena (save, restore,
              reset), rc, field, receiver and list element pointers, kept in a
              hub and read later, also from a spawned task; the model decides
              exactly which dereference panics and with which message
    ifaceptr  pointers a method returns into the payload of an interface value,
              kept in a hub and read after the place (a local, a global, a
              field, a heap field, an array element, a `var` parameter) was
              replaced, by any route, or ended (#2105)
    jsontargets  COUNT documents given to the json module built with scalar
              code, with SIMD and, where emcc is on PATH, for WebAssembly:
              the same values, errors and positions (#3343,
              tests/json/targets/targets.py)
    ctedge    comptime Float, String and list computation, read_file, comptime
              results as constants, E0230 / E0231 / E0232
    dropord   destruction order of objects, interfaces, lists, closures, rc;
              reference cycles
    resmove   values moved out of a Result nothing else owns (#2245):
              `call().expect(message)` and a `match` that gives a value, for
              a nocopy object, a list, a holder of both, an interface value
              and a tuple or enum that owns a list, each dropped once; E0327, E0286 / E0328 and E0337 for
              what must not build; the same verdict from `ironc check` with
              the borrow checker on and strict
    nocopy    closures and spawns borrowing nocopy values (each dropped once)
              and the captures rejected with E0286 (#512)
    lockfield the same over values holding a Mutex, RWLock or Channel in a
              field, an optional or an enum payload (#1828); run it with
              --valgrind, nothing prints when a lock is destroyed
    keeper    the same over values that keep a lock or a nocopy object in a
              list or a map they own (#2400): borrowed by an awaited spawn or
              a lambda that is only called, E0328 / E0286 elsewhere, when a
              spawn returns one, and when the await may join another task
    deferret  a local the function returns and a deferred statement that
              names it (#2743): the caller gets the value at the return, a
              list is found empty, any other value is copied, E0286 for a
              holder of a nocopy part, E0370 for a write through a ViewMut
    typetest  `x is T` and what it narrows (#2022): a field of T on a global
              `var`, a `var` a closure captures or a `var` parameter is E0348;
              elsewhere the block, an interface method after the variable is
              replaced and a `match` arm print what the model computes
    borrow    the borrow checker against the run-time pointer checks: no
              model of the output; a run that stops at a pointer check while
              every function is stamped `verified` fails (pf_borrow.py,
              docs/dev/BORROW-CHECK.md). PF_BORROW_COUNT and PF_BORROW_SEED
              replace COUNT and SEED (the long mode); --reduce shrinks a
              disagreement. With PF_BORROW_NAMED=1 the same programs call
              the methods of their `Hub` through its type (#3635)
    mutpair   programs and one mutation of each whose required outcome is
              known (#3342): a `free` before the last use, an inverted
              guard, `<=` for `<`; each mutant must be refused, stop
              or fail its test, in the default mode and with the borrow
              checker off and on (pf_mutpair.py)

    prog_fuzz.py AREA IRONC OUTDIR SEED [COUNT] [--valgrind | --helgrind [RTDIR] |
                 --drd [RTDIR] | --asan RTDIR | --tsan RTDIR | --opts] [--runs N]
    prog_fuzz.py --suite IRONC OUTDIR [AREA...] (the fixed seeds ctest runs)
    prog_fuzz.py --gen AREA SEED               (print one program and its output)
    prog_fuzz.py AREA IRONC OUTDIR SEED --reduce
        shrink a failing program by deleting and hoisting statements while
        it fails the same way; writes OUTDIR/reduced_AREA_SEED.iron

-j N runs N programs at a time. --runs N runs each binary N times (a
thread schedule that differs between runs can change the output). A run
longer than PF_TIMEOUT seconds (default 120; lower it to reduce a hang)
fails as a timeout.

--opts builds every program three ways, with the default pipeline,
--no-optimize (no IR passes) and --debug (C at -O0), and each binary must
produce the expected outcome: a difference between them is an optimizer
bug even where the model agrees with one of them.

--asan RTDIR compiles the C that `ironc build --emit-c` writes with
-fsanitize=address,undefined against a runtime built the same way into
RTDIR (built on first use from the source tree next to this script);
--tsan RTDIR does the same with -fsanitize=thread. --helgrind and --drd
run the binary under those valgrind tools; a reported race fails it. Given
an RTDIR, they build the program and the runtime at -O0 without inlining,
so valgrind_threads.supp can hide what the tools cannot model (C11 atomic
refcounts and one-time initialization, glibc's thread stack cache).

A program's expected outcome (pf_lang.Expected) is its output lines plus,
optionally: `errors`, diagnostic codes one of which the build must report
(the program does not build), and no code outside them and `also` (it would
be rejected for a reason nobody meant, and its verdict would say nothing);
`panic`, a text the error output must contain
after the lines; `leaks_ok`, leaks allowed (arena objects whose fields own
memory leak by definition, manual 6.6). A generator sets them on the
Expected its model returns, or as attributes (`expect_panic`, `leaks_ok`).
The leak checkers are off for a program that panics or allows leaks.

Exit status 1 when any program fails; failing programs are kept under
OUTDIR/fail/.
"""
import glob
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import pf_watch  # noqa: E402
from pf_lang import Bail, Expected  # noqa: E402

AREAS = ('stmt', 'coll', 'obj', 'closure', 'conc', 'arena', 'num', 'generic', 'ptr', 'comptime',
         'numedge', 'genedge', 'ptredge', 'ctedge', 'strcoll', 'dropord',
         'sync', 'arenax', 'jsonp', 'crypto', 'http', 'reflect', 'nocopy', 'soa', 'fusible', 'ptrlife',
         'lockfield', 'typetest', 'borrow', 'ifaceptr', 'resmove', 'keeper', 'deferret')


def generator(area):
    mod = __import__('pf_' + area)
    return mod.generate


def make_gen(area, seed):
    gen = generator(area)
    for attempt in range(50):
        rng = random.Random(f'{area}-{seed}-{attempt}')
        try:
            return gen(rng)
        except Bail:
            continue
        except RecursionError:
            continue
    raise RuntimeError(f'{area} seed {seed}: no program after 50 attempts')


def expected_of(g, cached=False):
    """g's expected output. A generator that runs its model while
    generating (a threaded model is slow) keeps it in lines_cache, which
    make_program may reuse; the reducer always runs the model again."""
    lines = getattr(g, 'lines_cache', None) if cached else None
    m = lines if lines is not None else g.model()
    e = Expected(m, errors=getattr(m, 'errors', None),
                 panic=getattr(m, 'panic', None) or getattr(g, 'expect_panic', None),
                 also=getattr(m, 'also', None))
    e.leaks_ok = bool(getattr(m, 'leaks_ok', False) or getattr(g, 'leaks_ok', False)
                      or e.panic)
    # output the model does not predict (pf_soa: copy and drop hooks); the
    # program is checked by comparing its two layouts
    e.any_output = bool(getattr(g, 'any_output', False))
    # files the program reads (comptime read_file), written next to it
    e.files = dict(getattr(g, 'files', None) or {})
    # `ironc check` with the borrow checker on and strict must give the
    # verdict of the build (pf_resmove)
    e.check_modes = bool(getattr(g, 'check_modes', False))
    return e


def make_program(area, seed):
    g = make_gen(area, seed)
    return g.render(), expected_of(g, cached=True)


# ------------------------------------------------------------ asan runtime

SAN_COMMON = ['-g', '-O1', '-fno-omit-frame-pointer', '-std=gnu17', '-fwrapv',
              '-fno-strict-aliasing', '-ffp-contract=off', '-Wno-integer-overflow', '-w']
SAN_FLAGS = {
    'plain': ['-O3'],
    'asan': ['-fsanitize=address,undefined', '-fno-sanitize-recover=undefined'],
    'tsan': ['-fsanitize=thread'],
    # helgrind / DRD: the runtime's happens-before annotations on (neither
    # tool models C11 atomics), unoptimized and not inlined so the
    # suppressions in valgrind_threads.supp can name the atomic functions
    'vg': ['-O0', '-fno-inline', '-DIRON_VALGRIND_ANNOTATE'],
}
VG_SUPP = os.path.join(HERE, 'valgrind_threads.supp')
SAN = SAN_COMMON + SAN_FLAGS['asan']


def build_asan_rt(rtdir, flavor='asan'):
    san = SAN_COMMON + SAN_FLAGS[flavor]
    src = os.path.normpath(os.path.join(HERE, '..', '..', 'src'))
    os.makedirs(rtdir, exist_ok=True)
    files = [f for f in glob.glob(os.path.join(src, 'runtime', 'iron_*.c'))
             if 'win_crt0' not in f and 'gencheck_count' not in f]
    files += [os.path.join(src, 'stdlib', f'iron_{n}.c') for n in
              ('math', 'io', 'time', 'log', 'hint', 'net', 'http', 'tls', 'websocket',
               'encoding', 'json', 'crypto')]
    files += [os.path.join(src, 'util', n) for n in ('stb_ds_impl.c', 'arena.c', 'strbuf.c')]
    flags = san + ssl_flags() + [f'-I{src}', f'-I{src}/vendor', f'-I{src}/stdlib']
    # Preprocessing includes the transitive headers and target-specific macros.
    compiler = shutil.which('clang') or 'clang'
    key = hashlib.sha256(json.dumps([compiler, flags]).encode())
    key.update(subprocess.check_output([compiler, '--version']))
    files.sort()
    for source in files:
        key.update(hashlib.sha256(subprocess.check_output(
            [compiler, *flags, '-E', source])).digest())
    lib = os.path.join(rtdir, f'libironrt_{flavor}_{key.hexdigest()}.a')
    if os.path.isfile(lib):
        return lib
    # Concurrent invocations may populate the same key. Publish only a
    # complete archive and keep each compiler's objects private.
    with tempfile.TemporaryDirectory(dir=rtdir) as work:
        objs = []
        for source in files:
            obj = os.path.join(work, os.path.basename(source)[:-2] + '.o')
            subprocess.run([compiler, *flags, '-c', source, '-o', obj], check=True)
            objs.append(obj)
        archive = os.path.join(work, 'runtime.a')
        subprocess.run(['ar', 'rcs', archive, *objs], check=True)
        os.replace(archive, lib)
    return lib


def ssl_flags():
    """OpenSSL for the crypto, tls and https code of the sanitizer runtime,
    when its headers are installed (as the compiler builds programs that
    import crypto or http)."""
    return ['-DIRON_HAVE_OPENSSL=1'] if os.path.exists('/usr/include/openssl/evp.h') else []


def ssl_libs():
    return ['-lssl', '-lcrypto'] if ssl_flags() else []


def program_executable(directory, stem):
    return os.path.join(directory, stem + ('.exe' if os.name == 'nt' else '.bin'))


def asan_build(ironc, src, workdir, exe, rtlib, flavor='asan', build_args=()):
    name = os.path.splitext(os.path.basename(src))[0]
    # --emit-c uses the output basename; choose it explicitly on every host.
    emit = [ironc, 'build', '--borrow-check=off', *build_args, '--emit-c', os.path.abspath(src), '-o', name]
    b = subprocess.run(emit, cwd=workdir, capture_output=True, text=True)
    if b.returncode != 0:
        return b
    c = os.path.join(workdir, '.iron-build', name + '.c')
    s = os.path.normpath(os.path.join(HERE, '..', '..', 'src'))
    system_libs = ['-lws2_32', '-liphlpapi', '-lbcrypt'] if os.name == 'nt' else ['-lm', '-lpthread']
    includes = [f'-I{s}', f'-I{s}/vendor', f'-I{s}/stdlib']
    link = ['clang', *SAN_COMMON, *SAN_FLAGS[flavor], *ssl_flags(), *includes, c, rtlib,
            *system_libs, *ssl_libs(), '-o', exe]
    return subprocess.run(link, capture_output=True, text=True)


# ----------------------------------------------------------------- running

def normalize_panic(panic, directory):
    """Make only source sites inside this variant relative to its directory."""
    def site_file(filename):
        path = type(directory)(filename)
        if not path.is_absolute():
            path = Path.cwd() / path
        try:
            relative = path.relative_to(directory)
        except ValueError:
            return filename
        if '..' in relative.parts:
            return filename
        return '<program>/' + relative.as_posix()

    def json_site(obj):
        if isinstance(obj.get('file'), str):
            obj['file'] = site_file(obj['file'])
        return obj

    lines = []
    for line in panic.split('\n'):
        if line.startswith('{"panic":'):
            # Decode file strings before interpreting Windows path separators.
            try:
                line = json.dumps(json.loads(line, object_hook=json_site))
            except ValueError:
                pass  # Leave malformed diagnostics visible to the comparison.
        else:
            match = re.fullmatch(r'(  (?:[a-z ]+ )?site: )(.+)(:\d+)', line)
            if match:
                line = match[1] + site_file(match[2]) + match[3]
        lines.append(line)
    return '\n'.join(lines)


def outcome(directory):
    with open(os.path.join(directory, 'outcome.json'), encoding='utf-8') as f:
        value = json.load(f)
    value['panic'] = normalize_panic(value['panic'], Path(directory).absolute())
    return value


def check(ironc, outdir, area, seed, mode='plain', rtlib=None):
    """Build and run one program. Returns (status, message)."""
    src_text, expected = make_program(area, seed)
    d = os.path.join(outdir, f'{area}_{seed}')
    st, msg, _ = check_text(ironc, d, f'{area}_{seed}', src_text, expected, mode, rtlib)
    if st == 'ok' and area == 'soa':
        # Keep the same source basename and lines, so panic sites compare
        # exactly after replacing only the differing absolute directory.
        aos = os.path.join(d, 'aos')
        aos_text = src_text.replace(', layout: soa]', ']')
        st, msg, _ = check_text(ironc, aos, f'{area}_{seed}', aos_text, expected, mode, rtlib)
        if st == 'ok' and outcome(d) != outcome(aos):
            st, msg = 'wrong', 'SoA and AoS output, exit code or panic differs'
    if st == 'ok' and area == 'fusible':
        st, msg = check_fusible(ironc, d, f'{area}_{seed}', src_text, expected, mode, rtlib)
    if st == 'ok':
        shutil.rmtree(d, ignore_errors=True)
    return st, msg


def check_fusible(ironc, d, name, src_text, expected, mode, rtlib):
    """The checks of the fusible area (pf_fusible.py) after the program as
    written passed: the same program with its `//iron:fusible` hints removed
    and with --no-optimize must behave the same, the optimized C must fuse
    exactly the lines the source marks, and W0618 must be reported for
    exactly the marked hints."""
    sys.path.insert(0, os.path.normpath(os.path.join(HERE, '..', 'integration')))
    import fusible_parity as fp

    texts = {'hinted': (src_text, ()), 'plain': (fp.strip_hints(src_text), ()),
             'noopt': (src_text, ('--no-optimize',))}
    for variant in ('plain', 'noopt'):
        text, args = texts[variant]
        vd = os.path.join(d, variant)
        st, msg, _ = check_text(ironc, vd, name, text, expected, mode, rtlib, args)
        if st != 'ok':
            return st, f'{variant}: {msg}'
        if outcome(vd) != outcome(d):
            return 'wrong', f'hinted and {variant} differ in output, exit code or panic'
    want_fused = fp.expected_fusion(src_text)
    want_warn = fp.expected_warnings(src_text)
    for variant, (text, args) in texts.items():
        cg = os.path.abspath(os.path.join(d, 'c_' + variant))
        os.makedirs(cg, exist_ok=True)
        csrc = os.path.join(cg, f'{name}.iron')
        with open(csrc, 'w', encoding='utf-8') as f:
            f.write(text)
        b = subprocess.run([ironc, 'build', '--borrow-check=off'] + list(args) + ['--emit-c', csrc, '-o', name], cwd=cg,
                           capture_output=True, text=True, encoding='utf-8', errors='replace')
        cfile = os.path.join(cg, '.iron-build', f'{name}.c')
        if b.returncode != 0 or not os.path.exists(cfile):
            return 'compile', f'{variant}: no generated C\n' + (b.stdout + b.stderr)[:2000]
        with open(cfile, encoding='utf-8', errors='replace') as f:
            have = fp.actual_fusion(f.read())
        target = [] if variant == 'noopt' else want_fused
        if have != target:
            return 'wrong', (f'{variant}: fused loops (line, stages) {have}, the rules give '
                             f'{target}')
        seen = fp.warnings_of(b.stdout + b.stderr)
        target_w = {} if variant == 'plain' else want_warn
        if sorted(l for l, _ in seen) != sorted(target_w) or any(
                target_w.get(l, '') not in m for l, m in seen):
            return 'wrong', (f'{variant}: W0618 warnings {seen}, the rules give '
                             f'{sorted(target_w.items())}')
    return 'ok', ''


def check_text(ironc, d, name, src_text, expected, mode='plain', rtlib=None,
               build_args=()):
    """Returns (status, message, signature)."""
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, f'{name}.iron')
    exe = program_executable(d, name)
    with open(src, 'w', encoding='utf-8') as f:
        f.write(src_text)
    for fname, content in (getattr(expected, 'files', None) or {}).items():
        with open(os.path.join(d, fname), 'w', encoding='utf-8', newline='') as f:
            f.write(content)
    errors = getattr(expected, 'errors', None)
    panic = getattr(expected, 'panic', None)
    with open(os.path.join(d, 'expected.txt'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(expected) + ('\n' if expected else ''))
        if errors:
            f.write('-- compile error: ' + ' or '.join(sorted(errors)) + '\n')
        if panic:
            f.write('-- then panics: ' + panic + '\n')
    if os.path.exists(exe):
        os.remove(exe)
    if mode == 'opts':
        for flags in ([], ['--no-optimize'], ['--debug', '--no-check-overflow']):
            st = check_text(ironc, d, name, src_text, expected, 'plain', rtlib, flags)
            if st[0] != 'ok':
                return (st[0], '[' + (' '.join(flags) or 'default') + '] ' + st[1], st[2])
        return st
    if mode in ('asan', 'tsan') or (mode == 'plain' and rtlib):
        b = asan_build(ironc, src, d, exe, rtlib, mode, build_args)
    elif mode in ('helgrind', 'drd') and rtlib:
        b = asan_build(ironc, src, d, exe, rtlib, 'vg', build_args)
    else:
        b = subprocess.run([ironc, 'build', '--borrow-check=off'] + list(build_args) + [src, '-o', exe], capture_output=True, text=True,
                           encoding='utf-8', errors='replace')
    out = b.stdout + b.stderr
    if getattr(expected, 'check_modes', False):
        # A rule decided in the type checker and the lowering holds with
        # the borrow checker on and strict: the same verdict, and for a
        # program that must not build one of its codes.
        for flag in ('--borrow-check=on', '--borrow-check=strict'):
            c = subprocess.run([ironc, 'check', flag, src], capture_output=True, text=True,
                               encoding='utf-8', errors='replace')
            ctext = c.stdout + c.stderr
            if (c.returncode == 0) != (b.returncode == 0):
                return ('wrong', f'`check {flag}` exits {c.returncode}, the build {b.returncode}:\n'
                        + ctext[:2000], ('wrong', 'modes'))
            if errors and not set(re.findall(r'error\[(E\d{4})\]', ctext)) & errors:
                return ('wrong', f'`check {flag}` reports none of ' + ' or '.join(sorted(errors))
                        + ':\n' + ctext[:2000], ('wrong', 'modes'))
    if errors:
        codes = set(re.findall(r'error\[(E\d{4})\]', out))
        stray = codes - errors - getattr(expected, 'also', set())
        if b.returncode != 0 and codes & errors and not stray:
            return 'ok', '', ('ok',)
        if b.returncode == 0:
            return ('wrong', 'built, but ' + ' or '.join(sorted(errors)) + ' was expected',
                    ('wrong', 'built'))
        first = next((l for l in out.splitlines()
                      if any(f'error[{c}]' in l for c in stray)), None) \
            or next((l for l in out.splitlines() if 'error' in l), '')
        only = ' and nothing else' if codes & errors else ''
        return ('compile', ' or '.join(sorted(errors)) + f' expected{only}, got:\n' + out[:4000],
                ('compile', norm(first)))
    if b.returncode != 0:
        first = next((l for l in out.splitlines() if 'error' in l), '')
        return 'compile', out[:4000], ('compile', norm(first))
    leaks_ok = getattr(expected, 'leaks_ok', False) or bool(panic)
    cmd = [exe]
    env = dict(os.environ)
    if mode == 'valgrind':
        cmd = ['valgrind', '--quiet', '--leak-check=' + ('no' if leaks_ok else 'full'),
               '--errors-for-leak-kinds=definite,indirect', '--error-exitcode=99', exe]
    if mode in ('helgrind', 'drd'):
        cmd = ['valgrind', '--quiet', f'--tool={mode}', '--error-exitcode=99',
               f'--suppressions={VG_SUPP}', exe]
    if mode == 'asan':
        # (LeakSanitizer does not exist on macOS: asking for it ends the run)
        leaks = 0 if leaks_ok or sys.platform == 'darwin' else 1
        env['ASAN_OPTIONS'] = (f'detect_leaks={leaks}:abort_on_error=0:exitcode=99:'
                               'detect_stack_use_after_return=1')
        env['UBSAN_OPTIONS'] = 'print_stacktrace=1:halt_on_error=1'
    if mode == 'tsan':
        env['TSAN_OPTIONS'] = 'halt_on_error=1:exitcode=99:second_deadlock_stack=1'
    for _ in range(max(1, int(os.environ.get('PF_RUNS', '1')))):
        st = run_once(cmd, env, expected, panic, d, mode)
        if st[0] != 'ok':
            break
    return st


def run_once(cmd, env, expected, panic, d, mode):
    try:
        # helgrind and DRD run a threaded program 20 to 100 times slower
        slow = 4 if mode in ('helgrind', 'drd') else 1
        limit = int(os.environ.get('PF_TIMEOUT', '120')) * slow
        r = pf_watch.timed_run(cmd, text=True, timeout=limit, env=env,
                               encoding='utf-8', errors='replace')
    except subprocess.TimeoutExpired:
        return 'timeout', ' '.join(map(str, cmd)), ('timeout', '')
    # Panic identity excludes stack traces, whose addresses vary per run.
    # Retain the panic header and source site, excluding native stack frames.
    panic_line = '\n'.join(line for line in r.stderr.splitlines()
                           if line.startswith('iron:') or line.startswith('  site:')
                           or line.startswith('{\"panic\":')) if panic else ''
    with open(os.path.join(d, 'outcome.json'), 'w', encoding='utf-8') as f:
        json.dump({'stdout': r.stdout, 'returncode': r.returncode, 'panic': panic_line}, f)
    got = r.stdout.splitlines()
    with open(os.path.join(d, 'got.txt'), 'w', encoding='utf-8') as f:
        f.write(r.stdout + ('\n-- stderr:\n' + r.stderr[:4000] if r.stderr else ''))
    err1 = next((l for l in r.stderr.splitlines()
                 if l.strip() and not l.startswith('==')), '')
    if 'Sanitizer' in r.stderr or 'definitely lost' in r.stderr:
        err1 = next((l for l in r.stderr.splitlines() if 'Sanitizer' in l or 'lost' in l), err1)
    sig = ('rc' if r.returncode else 'ok', norm(err1))
    if got != expected and not getattr(expected, 'any_output', False):
        sig = ('wrong',) + sig
        for i, (x, y) in enumerate(zip(expected, got)):
            if x != y:
                return ('wrong', f'line {i + 1}: expected {x!r} got {y!r} (rc={r.returncode})\n'
                        f'{r.stderr[:1500]}', sig)
        return 'wrong', (f'{len(expected)} lines expected, {len(got)} produced '
                         f'(rc={r.returncode})\n{r.stderr[:1500]}'), sig
    if panic is not None:
        if r.returncode == 99 or 'Sanitizer' in r.stderr:
            return 'memory', f'rc={r.returncode}\n{r.stderr[:3000]}', sig
        if r.returncode == 0 or panic not in r.stderr:
            return ('nopanic', f'expected a runtime error containing {panic!r} '
                    f'(rc={r.returncode})\n{r.stderr[:1500]}', ('nopanic', sig[1]))
        return 'ok', '', ('ok',)
    if r.returncode != 0:
        return ('memory' if r.returncode == 99 else 'crash',
                f'rc={r.returncode}\n{r.stderr[:3000]}', sig)
    return 'ok', '', ('ok',)


def norm(line):
    """A failure line with the program-specific parts taken out."""
    line = re.sub(r'/tmp/\S+|\S+\.iron', 'F', line)
    line = re.sub(r'0x[0-9a-f]+', 'A', line)
    return re.sub(r'\d+', 'N', line).strip()[:120]


# ---------------------------------------------------------------- reducer

def child_blocks(obj, out, seen):
    """Every Block reachable from obj (statements, functions, lambdas)."""
    from pf_lang import Block
    if id(obj) in seen:
        return
    seen.add(id(obj))
    if isinstance(obj, Block):
        out.append(obj)
        for s in obj.stmts:
            child_blocks(s, out, seen)
        return
    if isinstance(obj, (list, tuple)):
        for x in obj:
            child_blocks(x, out, seen)
        return
    d = getattr(obj, '__dict__', None)
    if d is None:
        return
    for k, v in d.items():
        if k in ('enum', 'fn', 'frame'):
            continue
        if isinstance(v, (list, tuple)) or hasattr(v, '__dict__'):
            child_blocks(v, out, seen)


def reduce_program(ironc, outdir, area, seed, mode='plain', rtlib=None, jobs=8):
    """Delete and hoist statements (and drop functions) while the program
    still fails the same way. Candidates are checked `jobs` at a time; the
    first one in program order that still fails is kept."""
    from concurrent.futures import ThreadPoolExecutor
    g = make_gen(area, seed)
    # A candidate with a deleted send or await blocks the threaded model
    # (pf_conc) until its timeout: keep that short while reducing.
    mod = sys.modules.get('pf_' + area)
    if hasattr(mod, 'TIMEOUT'):
        mod.TIMEOUT = 2
    d = os.path.join(outdir, f'reduce_{area}_{seed}')
    name = f'{area}_{seed}'
    st, msg, base = check_text(ironc, d, name, g.render(), expected_of(g), mode, rtlib)
    if st == 'ok':
        print('does not fail')
        return 1
    print(f'failure: {st} {base}', flush=True)
    tries = [0]
    pool = ThreadPoolExecutor(jobs)

    def first_failing(cands):
        """cands: (apply, undo) pairs. Returns the index of the first
        candidate that keeps the failure, or -1. Leaves the program as it
        was."""
        work = []
        for idx, (apply, undo) in enumerate(cands):
            apply()
            try:
                exp = expected_of(g)
                src = g.render()
                work.append((idx, src, exp))
            except Exception:
                # Bail, or an exit statement hoisted out of its loop or function
                pass
            undo()
        for k in range(0, len(work), jobs):
            batch = work[k:k + jobs]
            tries[0] += len(batch)
            futs = [pool.submit(check_text, ironc, f'{d}_{j}', name, src, exp, mode, rtlib)
                    for j, (idx, src, exp) in enumerate(batch)]
            for (idx, _, _), fu in zip(batch, futs):
                if fu.result()[2] == base:
                    for f2 in futs:
                        f2.result()
                    return idx
        return -1

    def deletion(lst, i, n):
        saved = lst[:]
        return (lambda: lst.__delitem__(slice(i, i + n)), lambda: lst.__setitem__(slice(None), saved))

    def hoist(lst, i, inner):
        saved = lst[:]
        return (lambda: lst.__setitem__(slice(i, i + 1), inner.stmts),
                lambda: lst.__setitem__(slice(None), saved))

    changed = True
    while changed:
        changed = False
        # segment programs (pf_seg.py): drop whole segments
        while hasattr(g, 'segs') and len(g.segs) > 1:
            cands = [deletion(g.segs, i, 1) for i in range(len(g.segs) - 1, -1, -1)]
            k = first_failing(cands)
            if k < 0:
                break
            cands[k][0]()
            changed = True
        while True:
            cands = [deletion(g.funcs, i, 1) for i in range(len(g.funcs) - 1, -1, -1)]
            k = first_failing(cands)
            if k < 0:
                break
            cands[k][0]()
            changed = True
        done = set()
        while True:
            # the blocks still in the program, outermost first; a block
            # whose statement was deleted is gone with it
            blocks = []
            child_blocks([g.mainblock] + [fe[0].body for fe in g.funcs], blocks, set())
            blk = next((b for b in blocks if id(b) not in done), None)
            if blk is None:
                break
            done.add(id(blk))
            chunk = max(1, len(blk.stmts))
            while chunk >= 1:
                while True:
                    cands = [deletion(blk.stmts, i, chunk)
                             for i in range(len(blk.stmts) - chunk, -1, -chunk)]
                    k = first_failing(cands)
                    if k < 0:
                        break
                    cands[k][0]()
                    changed = True
                chunk //= 2
            # hoist the body of a compound statement in its place
            while True:
                cands = []
                for i in range(len(blk.stmts) - 1, -1, -1):
                    inner = []
                    child_blocks(blk.stmts[i], inner, set())
                    cands += [hoist(blk.stmts, i, ib) for ib in inner[:4]]
                k = first_failing(cands)
                if k < 0:
                    break
                cands[k][0]()
                changed = True
        print(f'pass done, {tries[0]} tries, {len(g.render().splitlines())} lines', flush=True)
    pool.shutdown()
    src = g.render()
    exp = expected_of(g)
    with open(os.path.join(outdir, f'reduced_{name}.iron'), 'w', encoding='utf-8') as f:
        f.write(src)
    with open(os.path.join(outdir, f'reduced_{name}.expected'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(exp) + ('\n' if exp else ''))
    print(src)
    print('-- expected:')
    print('\n'.join(exp))
    print('-- failure:')
    print(check_text(ironc, d, name, src, exp, mode, rtlib)[1][:3000])
    return 0


def _check_job(a):
    try:
        with pf_watch.active(a[2], a[3]):
            return a[3], check(*a)
    except RuntimeError as e:
        return a[3], ('nogen', str(e))


def run(ironc, outdir, area, seeds, mode='plain', rtlib=None, quiet=False, jobs=1):
    bad = 0
    work = [(ironc, outdir, area, s, mode, rtlib) for s in seeds]
    if jobs > 1:
        from concurrent.futures import ProcessPoolExecutor
        ex = ProcessPoolExecutor(jobs)
        results = ex.map(_check_job, work, chunksize=1)
    else:
        results = map(_check_job, work)
    for seed, (st, msg) in results:
        if st == 'nogen':
            print(msg, flush=True)
            continue
        if st == 'compile':
            errs, keep = [], True
            for l in msg.splitlines():
                if l and not l[0].isspace():
                    keep = not l.startswith(('warning', 'note'))
                if keep:
                    errs.append(l)
            msg = '\n'.join(errs)
        if st != 'ok':
            bad += 1
            d = os.path.join(outdir, 'fail')
            os.makedirs(d, exist_ok=True)
            k = f'{area}_{seed}'
            for fn, out in ((f'{k}.iron', f'{k}.iron'), ('expected.txt', f'{k}.expected'),
                            ('got.txt', f'{k}.got')):
                p = os.path.join(outdir, k, fn)
                if os.path.exists(p):
                    shutil.copy(p, os.path.join(d, out))
            for p in glob.glob(os.path.join(outdir, k, 'data_*')):
                shutil.copy(p, os.path.join(d, os.path.basename(p)))
            print(f'{area} seed {seed}: {st.upper()} {os.path.join(d, k + ".iron")}\n'
                  + '\n'.join('    ' + l for l in msg.splitlines()[:30]), flush=True)
        elif not quiet:
            print(f'{area} seed {seed}: ok', flush=True)
    return bad


def _borrow_job(a):
    with pf_watch.active('borrow', a[2]):
        return _borrow_program(a)


def _borrow_program(a):
    import pf_borrow
    ironc, outdir, seed, rtlib = a
    name = f'borrow_{seed}'
    d = os.path.join(outdir, name)
    try:
        g = make_gen('borrow', seed)
        src = g.render()
        if os.environ.get('PF_BORROW_NAMED'):
            src = pf_borrow.named_calls(src)
            g.render = lambda: src
    except RuntimeError as e:
        return seed, {'status': 'nogen', 'detail': str(e)}
    build = (lambda src_, d_, exe_: asan_build(ironc, src_, d_, exe_, rtlib, 'plain')) \
        if rtlib else None
    import pf_borrow_areas
    res = pf_borrow_areas.classify(g, ironc, d, name, build=build)
    res.pop('stamps', None)
    res['tags'] = [g.family] + g.tags
    # what the generator knows, for the over-rejection metric
    res['safe'] = bool(g.safe)
    res['must'] = bool(getattr(g, 'must', False))
    if res['status'] == 'disagree' and pf_borrow.known_gap(g.tags):
        res['status'] = 'known_gap'
    return seed, res


RULES = ('B1', 'B2', 'B3', 'B4', 'B5', 'B7', 'unfinished')


def borrow_rejections(results):
    """The precision of the rules (#1124): of the programs that ran with a
    function the rule left unverified, how many never stopped at a run-time
    check. Such a run is split by what the generator knows: `false` (no path
    breaks a rule: a false rejection), `unseen` (a rule is broken on every
    run where no run-time check looks: a race, a pointer to a local left in
    a global) and `untaken` (a path breaks a rule, but not this run's).
    Returns {rule: {'rejected', 'aborted', 'no_abort', 'false', 'unseen',
    'untaken'}}."""
    out = {r: {'rejected': 0, 'aborted': 0, 'no_abort': 0, 'false': 0, 'unseen': 0,
               'untaken': 0} for r in RULES}
    for res in results:
        if not res.get('executed') or res.get('status') == 'timeout':
            continue
        for r in res.get('rules') or ():
            row = out.setdefault(r, {'rejected': 0, 'aborted': 0, 'no_abort': 0, 'false': 0,
                                     'unseen': 0, 'untaken': 0})
            row['rejected'] += 1
            if res.get('panic'):
                row['aborted'] += 1
                continue
            row['no_abort'] += 1
            row['false' if res.get('safe') else 'unseen' if res.get('must') else 'untaken'] += 1
    return out


def rejection_lines(metric):
    """The metric as text lines and as a markdown table."""
    text, md = [], ['| Rule | Rejected and ran | Stopped at a check | Never stopped | '
                    'of which no rule broken | rule broken unseen | path not taken |',
                    '|---|---|---|---|---|---|---|']
    for r, row in metric.items():
        n = row['rejected']
        if not n:
            continue
        rate = 100.0 * row['no_abort'] / n
        text.append(f'{r} {row["no_abort"]}/{n} ({rate:.1f}%; false {row["false"]}, '
                    f'unseen {row["unseen"]}, untaken {row["untaken"]})')
        md.append(f'| {r} | {n} | {row["aborted"]} | {row["no_abort"]} ({rate:.1f}%) | '
                  f'{row["false"]} | {row["unseen"]} | {row["untaken"]} |')
    return text, md


def run_borrow(ironc, outdir, seeds, jobs=1, rtlib=None):
    """The borrow area: no expected output; pf_borrow.classify compares the
    stamps with the run. Prints a line per failure and the totals, appends
    every result to OUTDIR/borrow_results.jsonl and keeps failing,
    rejected-but-clean (false_reject) and site_verified programs under
    OUTDIR/fail/, OUTDIR/false_reject/ and OUTDIR/site_verified/."""
    import pf_borrow
    from function_type_probe import rejects_missing_return
    os.makedirs(outdir, exist_ok=True)
    if not rejects_missing_return(ironc, outdir, pf_borrow.HELPERS['apply']):
        return 1
    # Every program carries the borrow audit's stamp table: its panic says
    # whether the check fired in code verified all the way down from main
    # (pf_borrow.classify compares that with the stamps).
    os.environ['IRON_BORROW_AUDIT'] = '1'
    work = [(ironc, outdir, s, rtlib) for s in seeds]
    if jobs > 1:
        from concurrent.futures import ProcessPoolExecutor
        results = ProcessPoolExecutor(jobs).map(_borrow_job, work, chunksize=1)
    else:
        results = map(_borrow_job, work)
    counts, bad = {}, 0
    tot = {'generated': 0, 'compiled': 0, 'all_verified': 0, 'executed': 0,
           'functions': 0, 'verified_functions': 0}
    log = open(os.path.join(outdir, 'borrow_results.jsonl'), 'a', encoding='utf-8')
    kept, gaps, mismatch = [], {}, 0
    models, model_known = {}, {}
    for seed, res in results:
        st = res['status']
        counts[st] = counts.get(st, 0) + 1
        mo = res.get('model')
        if mo:
            models[mo] = models.get(mo, 0) + 1
            if mo == 'known':
                for kn in res.get('model_detail', '').split(','):
                    model_known[kn] = model_known.get(kn, 0) + 1
        kept.append({k: res.get(k) for k in ('status', 'rules', 'panic', 'executed', 'safe',
                                             'must')})
        if st == 'known_gap':
            g = res.get('gap') or pf_borrow.known_gap(res.get('tags', [])) or '?'
            gaps[g] = gaps.get(g, 0) + 1
        mismatch += bool(res.get('audit_mismatch'))
        tot['generated'] += 1
        if 'stamps' in res or 'functions' in res:
            tot['compiled'] += 1
            tot['functions'] += res.get('functions', 0)
            tot['verified_functions'] += res.get('verified', 0)
            tot['all_verified'] += bool(res.get('all_verified'))
        tot['executed'] += bool(res.get('executed'))
        log.write(json.dumps({'seed': seed, **res}) + '\n')
        log.flush()
        k = f'borrow_{seed}'
        keep = {'false_reject': 'false_reject', 'site_verified': 'site_verified'}.get(st)
        if st in pf_borrow.FAILING:
            bad += 1
            keep = 'fail'
            print(f'borrow seed {seed}: {st.upper()} {os.path.join(outdir, keep, k + ".iron")}\n'
                  + '\n'.join('    ' + l for l in str(res.get('detail', '')).splitlines()[:12]),
                  flush=True)
        if mo == 'disagree':
            # the checker and the reference model of the rules differ
            bad += 1
            keep = 'fail'
            print(f'borrow seed {seed}: MODEL {os.path.join(outdir, keep, k + ".iron")}\n'
                  + '\n'.join('    ' + l for l in res.get('model_detail', '').splitlines()[:12]),
                  flush=True)
        if keep:
            kd = os.path.join(outdir, keep)
            os.makedirs(kd, exist_ok=True)
            p = os.path.join(outdir, k, k + '.iron')
            if os.path.exists(p):
                shutil.copy(p, os.path.join(kd, k + '.iron'))
        shutil.rmtree(os.path.join(outdir, k), ignore_errors=True)
    log.close()
    print('borrow: ' + ', '.join(f'{k} {v}' for k, v in tot.items()), flush=True)
    print('borrow: ' + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())), flush=True)
    metric = borrow_rejections(kept)
    text, md = rejection_lines(metric)
    print('borrow: rejected without a run-time stop, by rule: ' + '; '.join(text), flush=True)
    if mismatch:
        print(f'borrow: {mismatch} disagreements the run\'s own audit did not report', flush=True)
    model_line = ', '.join(f'{k} {v}' for k, v in sorted(models.items()))
    if model_known:
        model_line += ' (' + ', '.join(f'{k} {v}' for k, v in sorted(model_known.items())) + ')'
    if models:
        print('borrow: reference model: ' + model_line, flush=True)
    summary = {'seeds': [min(seeds), max(seeds)] if len(seeds) else [], 'totals': tot,
               'outcomes': counts, 'known_gaps': gaps, 'audit_mismatch': mismatch,
               'rejections': metric, 'model': models, 'model_known': model_known}
    with open(os.path.join(outdir, 'borrow_summary.json'), 'w', encoding='utf-8') as f:
        json.dump(summary, f, indent=1, sort_keys=True)
    step = os.environ.get('GITHUB_STEP_SUMMARY')
    if step:
        with open(step, 'a', encoding='utf-8') as f:
            f.write(f'### Borrow checker against the run time (seeds {min(seeds)} to {max(seeds)})\n\n'
                    + ', '.join(f'{k} {v}' for k, v in sorted(counts.items())) + '\n\n'
                    + 'Programs a rule rejects that never stopped at a run-time check '
                    '(docs/dev/BORROW-CHECK.md, "Run-time checks as an oracle"):\n\n'
                    + '\n'.join(md) + '\n\n'
                    + ('The reference model of the rules against the stamps and summaries '
                       '(`life`, `iter` and `consume` programs): ' + model_line + '\n\n'
                       if models else ''))
    return bad


def reduce_borrow(ironc, outdir, seed, path=None, rtlib=None):
    """Shrink a disagreement: delete lines and brace-balanced blocks while
    the program still stops at the same pointer check with every function
    stamped verified. Writes OUTDIR/reduced_borrow_SEED.iron."""
    import pf_borrow
    os.environ['IRON_BORROW_AUDIT'] = '1'
    src = open(path).read() if path else make_gen('borrow', seed).render()
    d = os.path.join(outdir, f'reduce_borrow_{seed}')
    build = (lambda src_, d_, exe_: asan_build(ironc, src_, d_, exe_, rtlib, 'plain')) \
        if rtlib else None
    first = pf_borrow.classify(ironc, d, 'r', src, build=build)
    if first['status'] != 'disagree':
        print(f'not a disagreement: {first["status"]} {first.get("detail", "")}')
        return 1
    want = first['panic']

    def same(text):
        r = pf_borrow.classify(ironc, d, 'r', text, build=build)
        return r['status'] == 'disagree' and r['panic'] == want

    lines = src.split('\n')
    changed = True
    while changed:
        changed = False
        i = 0
        while i < len(lines):
            # a line, or a line that opens a block together with its block
            ends = [i + 1]
            if lines[i].rstrip().endswith('{'):
                depth, j = 0, i
                while j < len(lines):
                    depth += lines[j].count('{') - lines[j].count('}')
                    j += 1
                    if depth <= 0:
                        break
                ends.insert(0, j)
            for e in ends:
                cand = lines[:i] + lines[e:]
                if cand != lines and same('\n'.join(cand)):
                    lines, changed = cand, True
                    break
            else:
                i += 1
    out = os.path.join(outdir, f'reduced_borrow_{seed}.iron')
    with open(out, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines))
    print('\n'.join(lines))
    print(f'-- {want}; written to {out}')
    shutil.rmtree(d, ignore_errors=True)
    return 0


# The fixed seeds ctest runs (prog_fuzz): each area's programs found bugs
# when they were added, so they guard the fixes.
SUITE = {'stmt': range(1, 9), 'coll': range(1, 9), 'obj': range(1, 9), 'closure': range(1, 9),
         'conc': range(1, 9), 'arena': range(1, 9),
         'num': range(1, 9), 'generic': range(1, 9), 'ptr': (1, 2, 3, 4, 5, 22, 26, 41),
         'comptime': range(1, 9),
         # the edge case areas: their first seeds found the bugs fixed with
         # them (#466 .. #505); about a minute per ctest entry
         'numedge': range(1, 49), 'strcoll': range(1, 49), 'genedge': range(1, 49),
         'ptredge': range(1, 49), 'ctedge': range(1, 25), 'dropord': range(1, 25),
         'sync': range(1, 9), 'arenax': range(1, 9), 'jsonp': range(1, 7), 'crypto': range(1, 7),
         'http': range(1, 5), 'reflect': range(1, 9), 'nocopy': range(1, 33), 'lockfield': range(1, 49),
         'keeper': range(1, 97),
         # a returned local a deferred statement names (#2743)
         'deferret': range(1, 97),
         'typetest': range(1, 49),
         'soa': range(1, 25),
         'fusible': range(1, 13),
         # (60 and 186 keep an element lent to a `?*T` parameter and read
         # it after the list moved, #2766)
         'ptrlife': list(range(1, 41)) + [60, 186], 'ptrlife_opts': range(1001, 1013),
         # pointers into the payload of an interface value (#2105): every
         # seed of the first 400 that reads a pointer after its place was
         # replaced read the new value as the old type before the fix
         'ifaceptr': range(1, 61), 'ifaceptr_opts': range(1001, 1021),
         # values moved out of a Result nothing else owns (#2245)
         'resmove': range(1, 81), 'resmove_opts': range(1001, 1025)}
# `--suite IRONC OUTDIR` runs these; the other areas have ctest entries of
# their own (`--suite IRONC OUTDIR conc`, `... num generic ptr comptime`,
# `... sync arenax`, `... jsonp crypto http`).
SUITE_DEFAULT = ('stmt', 'coll', 'obj', 'closure')


def main(argv):
    if argv[0] == '--gen' and argv[1] == 'mutpair':
        import pf_mutpair
        p = pf_mutpair.pair(int(argv[2]))
        print(f'{p.original()}\n-- expected:\n' + '\n'.join(p.out))
        print(f'-- {p.rule} {p.shape}, needs ' + ', '.join(
            f'{m}: {" or ".join(sorted(k))}' for m, k in p.need.items()) + f':\n{p.mutant()}')
        return 0
    if argv[0] == '--gen':
        src, out = make_program(argv[1], int(argv[2]))
        print(src)
        print('-- expected:')
        print('\n'.join(out))
        return 0
    if argv[0] == '--suite':
        ironc, outdir = os.path.abspath(argv[1]), argv[2]
        rest = argv[3:]
        mode = 'plain'
        if rest and rest[0] == '--opts':
            mode, rest = 'opts', rest[1:]
        areas = rest or SUITE_DEFAULT
        jobs = min(4, os.cpu_count() or 1)
        bad = 0
        for key in areas:
            # `<area>_opts` names a second seed set of the area (--opts runs)
            area = key[:-5] if key.endswith('_opts') else key
            seeds = SUITE[key]
            if area not in available():
                continue
            n = run(ironc, outdir, area, seeds, mode=mode, quiet=True, jobs=jobs)
            print(f'{key}: {len(seeds) - n}/{len(seeds)} ok')
            bad += n
        return 1 if bad else 0
    mode, rtlib, jobs, reduce = 'plain', None, 1, False
    args = []
    i = 0
    while i < len(argv):
        if argv[i] == '--reduce':
            reduce = True
        elif argv[i] == '-j':
            jobs = int(argv[i + 1])
            i += 1
        elif argv[i].startswith('-j') and argv[i][2:].isdigit():
            jobs = int(argv[i][2:])
        elif argv[i] in ('--valgrind', '--opts'):
            mode = argv[i][2:]
        elif argv[i] in ('--helgrind', '--drd'):
            # RTDIR is optional: with it, programs and runtime are built
            # unoptimized for the suppressions (see SAN_FLAGS['vg'])
            mode = argv[i][2:]
            if i + 1 < len(argv) and not argv[i + 1].startswith('-') and \
                    not argv[i + 1].isdigit() and len(args) >= 4:
                rtlib = build_asan_rt(argv[i + 1], 'vg')
                i += 1
        elif argv[i] == '--runs':
            os.environ['PF_RUNS'] = argv[i + 1]
            i += 1
        elif argv[i] == '--cached-runtime':
            rtlib = build_asan_rt(argv[i + 1], 'plain')
            i += 1
        elif argv[i] in ('--asan', '--tsan'):
            mode = argv[i][2:]
            rtlib = build_asan_rt(argv[i + 1], mode)
            i += 1
        else:
            args.append(argv[i])
        i += 1
    area, ironc, outdir, seed = args[0], os.path.abspath(args[1]), args[2], int(args[3])
    count = int(args[4]) if len(args) > 4 else 1
    if area == 'mutpair':
        import pf_mutpair
        return 1 if pf_mutpair.run(ironc, os.path.abspath(outdir), range(seed, seed + count),
                                   jobs) else 0
    if area == 'borrow':
        if reduce:
            return reduce_borrow(ironc, outdir, seed, args[4] if len(args) > 4 else None, rtlib)
        seed = int(os.environ.get('PF_BORROW_SEED', seed))
        count = int(os.environ.get('PF_BORROW_COUNT', count))
        return 1 if run_borrow(ironc, outdir, range(seed, seed + count), jobs, rtlib) else 0
    if area == 'jsontargets':
        # COUNT documents, not programs: the json module built with and
        # without SIMD and for the web (tests/json/targets/targets.py)
        sys.path.insert(0, os.path.join(HERE, '..', 'json', 'targets'))
        import targets
        return targets.run(ironc, outdir, seed, count)
    if reduce:
        return reduce_program(ironc, outdir, area, seed, mode, rtlib, jobs=max(jobs, 8))
    bad = run(ironc, outdir, area, range(seed, seed + count), mode, rtlib,
              quiet=count > 20, jobs=jobs)
    print(f'{area}: {count - bad}/{count} ok ({mode})', flush=True)
    return 1 if bad else 0


def available():
    return [a for a in AREAS if os.path.exists(os.path.join(HERE, f'pf_{a}.py'))]


if __name__ == '__main__':
    if os.name == 'posix' and 'PF_CTEST_TIMEOUT' in os.environ:
        sys.exit(pf_watch.supervise([sys.executable, '-u', *sys.argv],
                                    int(os.environ['PF_CTEST_TIMEOUT'])))
    sys.exit(main(sys.argv[1:]))
