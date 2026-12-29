#!/usr/bin/env python3
"""--dev (#3514): the C at -O0, and nothing else different.

A sample of the corpus's programs is built both ways and has to print the
same and end with the same status; then the flag, the key in iron.toml and
what they do together are checked on a package by the
program that comes out.

Usage: dev_build.py IRON_BIN CORPUS_DIR [--sample N] [--seed N] [--jobs N]
"""
import argparse, concurrent.futures, os, pathlib, random, re, subprocess, sys, tempfile

# Programs whose output is a time, an address or the order of threads.
VARIES = re.compile(r'import (time|net|http|websocket|raylib|ml|mysql|sqlite|os)\b|Time\.|Clock|spawn|random|Random|'
                    r'cycles|elapsed|address', re.I)


def run(cmd, cwd=None, timeout=600):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=timeout)
    return r.returncode, r.stdout.decode(errors='replace')


def both(ironc, source, tmp):
    """None when the program does the same both ways, 'skip' when it does not build."""
    results = []
    for mode in ([], ['--dev']):
        out = pathlib.Path(tmp) / (source.stem + '-'.join(['', *mode]) + f'-{abs(hash(source))}')
        code, text = run([ironc, 'build', '--borrow-check=off', source, '--output', out, *mode])
        if code:
            if not mode:
                return 'skip'
            return f'{source}: does not build with --dev\n{text}'
        results.append(run([out], cwd=tmp))
        out.unlink()
    if results[0] != results[1]:
        return f'{source}: differs\n--- default: {results[0][0]}\n{results[0][1]}\n--- --dev: ' \
               f'{results[1][0]}\n{results[1][1]}'
    return None


def package(iron, tmp):
    pkg = pathlib.Path(tmp) / 'pkg'
    (pkg / 'src').mkdir(parents=True)
    (pkg / 'src/main.iron').write_text('func main() {\n    println("same")\n}\n\ntest "one" { assert(1 == 1) }\n')

    def level(cmd, dev, *flags):
        key = f'[build]\ndev = "{dev}"\n' if dev else ''
        (pkg / 'iron.toml').write_text(f'[package]\nname = "pkg"\nversion = "0.1.0"\n{key}')
        code, text = run([iron, cmd, *flags], cwd=pkg)
        return code, text

    def program(dev, *flags):
        """The program, without the random name of the generated C file."""
        code, text = level('build', dev, *flags)
        if code:
            sys.exit(f'FAIL: iron build {flags} with dev = {dev}\n{text}')
        built = (pkg / 'target' / 'pkg').with_suffix(iron.suffix).read_bytes()
        return re.sub(rb'iron_\w{6}\.c', b'', built)

    # The two programs that are meant: a flag of IRON_CC_FLAGS comes last.
    fast = program(None)
    os.environ['IRON_CC_FLAGS'] = '-O0'
    plain = program(None)
    del os.environ['IRON_CC_FLAGS']
    if fast == plain:
        sys.exit('FAIL: the level of the C compiler changes nothing in this program')

    def optimized(dev, *flags):
        return program(dev, *flags) != plain

    for dev, flags, want in ((None, [], True), (None, ['--dev'], False), ('on', [], False), ('off', [], True),
                             ('on', ['--no-dev'], True), ('off', ['--dev'], False), ('on', ['--release'], True),
                             (None, ['--dev', '--no-dev'], True)):
        if optimized(dev, *flags) != want:
            sys.exit(f'FAIL: iron build {flags} with dev = {dev}: optimized is {not want}')
    for dev, flags in ((None, ['--dev']), ('on', [])):
        for cmd, said in (('test', '1 passed'), ('run', 'same')):
            code, text = level(cmd, dev, *flags)
            if code or said not in text:
                sys.exit(f'FAIL: iron {cmd} {flags} with dev = {dev}\n{text}')
    for dev, flags, said in ((None, ['--dev', '--release'], '--dev and --release'), ('yes', [], '[build] dev must be')):
        code, text = level('build', dev, *flags)
        if code == 0 or said not in text:
            sys.exit(f'FAIL: iron build {flags} with dev = {dev} is accepted\n{text}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('iron', type=lambda p: pathlib.Path(p).resolve())
    ap.add_argument('corpus', type=pathlib.Path)
    ap.add_argument('--sample', type=int, default=24)
    ap.add_argument('--seed', type=int, default=3514)
    ap.add_argument('--jobs', type=int, default=2)
    a = ap.parse_args()
    ironc = a.iron.parent / ('ironc' + a.iron.suffix)
    programs = []
    for p in sorted(a.corpus.rglob('*.iron')):
        text = p.read_text(errors='replace')
        if re.search(r'^func main\(\)', text, re.M) and not VARIES.search(text):
            programs.append(p.resolve())
    rng = random.Random(a.seed)
    chosen = rng.sample(programs, min(a.sample, len(programs)))
    with tempfile.TemporaryDirectory(prefix='iron-dev-build-') as tmp:
        package(a.iron, tmp)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            results = list(pool.map(lambda p: both(ironc, p, tmp), chosen))
    bad = [r for r in results if r and r != 'skip']
    compared = sum(r is None for r in results)
    if bad:
        sys.exit('FAIL: ' + '\n\n'.join(bad))
    if compared * 2 < len(chosen):
        sys.exit(f'FAIL: only {compared} of {len(chosen)} programs build')
    print(f'dev_build OK: {compared} programs do the same with --dev, {len(chosen) - compared} do not build alone')


if __name__ == '__main__':
    main()
