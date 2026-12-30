#!/usr/bin/env python3
"""Kept results of whole commands (src/cli/result_cache.h) against fresh ones.

Packages are made of a program of the corpus, a module it does not know
about, a vendored package and a file read at compile time, and
then edited at random: a source, an imported file, the file read at compile
time, iron.toml, the flags, the environment, the time stamps, the kept
entries, the program that was built. After every edit `iron check`, `iron
build` and `iron test` have to do what they do with no kept result: the same
exit status, the same text and, for a build, the same program.
A second run with nothing changed has to use the kept result, so the test
fails too when the cache stops working.

Usage: edits.py IRON_BIN CORPUS_DIR [--packages N] [--steps N] [--seed N] [--sanitized]
"""
import argparse, hashlib, itertools, os, pathlib, platform, random, re, shutil, subprocess, sys, tempfile

EXTRA = '''pub func extra_{n}(a: Int) -> Int {{
    return a * {k} + {j}
}}

test "extra {n}" {{
    assert(extra_{n}(2) == {want})
}}
'''


# The keys of iron.toml that stand under [build].
BUILD_KEYS = ('simd', 'check_overflow')


def extra(n, k, j, wrong=False):
    return EXTRA.format(n=n, k=k, j=j, want=2 * k + j + (1 if wrong else 0))


def no_cache_here(iron):
    """Why this build of the compiler keeps no results, or None."""
    if sys.platform == 'win32':
        return 'no result cache on Windows'
    if sys.platform == 'linux' and platform.libc_ver()[0] != 'glibc':
        return 'the C library is not glibc'
    if re.search(rb'__(asan|tsan|msan)_init', (pathlib.Path(iron).parent / 'ironc').read_bytes()):
        return 'a sanitizer build keeps no results'
    return None


class Package:
    def __init__(self, iron, where, source, rng):
        self.iron, self.dir, self.rng = iron, where, rng
        self.toml = {'borrow_check': None, 'warnings_as_errors': None, 'simd': None, 'check_overflow': None}
        self.flags, self.env = [], {}
        (where / 'src').mkdir(parents=True)
        (where / 'vendor' / 'dep' / 'src').mkdir(parents=True)
        self.main = source
        self.write('src/main.iron', source)
        self.write('src/extra.iron', extra(1, 3, 1))
        self.write('src/note.txt', 'one')
        self.write('src/note.iron', 'val NOTE: String = comptime read_file("note.txt")\n'
                                    'pub func note() -> String { return NOTE }\n')
        self.write('vendor/dep/iron.toml', '[package]\nname = "dep"\nversion = "0.1.0"\ntype = "lib"\n')
        self.write('vendor/dep/src/lib.iron', extra(2, 5, 0))
        self.write_toml()

    def write(self, name, text):
        (self.dir / name).write_text(text)

    def write_toml(self):
        lines = ['[package]', 'name = "pkg"', 'version = "0.1.0"']
        lines += [f'{k} = "{v}"' for k, v in self.toml.items() if v and k not in BUILD_KEYS]
        lines += ['[build]'] + [f'{k} = "{self.toml[k]}"' for k in BUILD_KEYS if self.toml[k]]
        self.write('iron.toml', '\n'.join(lines) + '\n')

    def run(self, cmd, *more):
        env = dict(os.environ, IRON_RESULT_CACHE_TRACE='1', **self.env)
        for name in ('IRON_NO_CACHE', 'IRON_NO_C_CACHE', 'IRON_BUILD_KEY_FILE', 'IRON_BUILD_KEY_DIR'):
            env.pop(name, None)
        not_for = {'build': (), 'test': ('--release',),
                   'check': ('--release', '--check-overflow', '--no-check-overflow')}[cmd]
        flags = [f for f in self.flags if f not in not_for]
        r = subprocess.run([self.iron, cmd, *flags, *more], cwd=self.dir, env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
        trace = re.findall(r'^result cache: (.*)$', r.stdout, re.M)
        text = re.sub(r'^result cache: .*\n', '', r.stdout, flags=re.M)
        return r.returncode, re.sub(r' in \d+\.\d+s', '', text), trace

    def fresh(self, cmd, everything):
        """With no kept result to use: --no-cache, or, since that compiles the
        runtime too and takes a hundred times longer, the results put aside."""
        if everything:
            r = self.run(cmd, '--no-cache')
            if r[2]:
                sys.exit(f'FAIL: {cmd} --no-cache uses the cache: {r[2]}')
            return r
        kept, aside = self.dir / 'target/.iron-cache/results', self.dir / 'aside'
        if kept.exists():
            kept.rename(aside)
        r = self.run(cmd)
        shutil.rmtree(kept, ignore_errors=True)
        if aside.exists():
            aside.rename(kept)
        return r

    def program(self):
        """The digest of the program without the name of the generated C file
        (in the symbol table, and in __FILE__): it is a random one."""
        p = self.dir / 'target' / 'pkg'
        if not p.exists():
            return None
        return hashlib.sha256(re.sub(rb'iron_\w{6}\.c', b'iron_xxxxxx.c', p.read_bytes())).hexdigest()

    # Edits. Each gives what it did.
    def edit(self):
        kinds = [self.edit_main, self.edit_extra, self.edit_vendor, self.edit_note, self.edit_toml,
                 self.edit_flags, self.edit_env, self.edit_file_set, self.edit_mtime, self.edit_entry,
                 self.edit_program, self.edit_back]
        return self.rng.choice(kinds)()

    def edit_main(self):
        n = self.rng.randrange(1000)
        what = self.rng.choice(['comment', 'code', 'break'])
        add = {'comment': f'\n// {n}\n', 'code': f'\nfunc added_{n}() -> Int {{ return {n} }}\n',
               'break': '\nfunc broken( {\n'}[what]
        self.write('src/main.iron', self.main + add)
        return f'main: {what}'

    def edit_extra(self):
        k, wrong = self.rng.randrange(9), self.rng.random() < 0.3
        self.write('src/extra.iron', extra(1, k, 4, wrong))
        return f'imported file: {k} {wrong}'

    def edit_vendor(self):
        k = self.rng.randrange(9)
        self.write('vendor/dep/src/lib.iron', extra(2, k, 1))
        return f'vendored file: {k}'

    def edit_note(self):
        note = self.dir / 'src/note.txt'
        if self.rng.random() < 0.3 and note.exists():
            note.unlink()
            return 'compile-time file: removed'
        # The same length and time stamp: only the content tells.
        stamp = note.stat().st_mtime_ns if note.exists() else 10 ** 18
        text = self.rng.choice(['one', 'two', 'six', 'ten'])
        self.write('src/note.txt', text)
        os.utime(note, ns=(stamp, stamp))
        return f'compile-time file: {text}'

    def edit_toml(self):
        key, values = self.rng.choice([('borrow_check', [None, 'on', 'off', 'strict']),
                                       ('warnings_as_errors', [None, 'on']),
                                       ('simd', [None, 'baseline', 'off']),
                                       ('check_overflow', [None, 'on', 'off'])])
        self.toml[key] = self.rng.choice(values)
        self.write_toml()
        return f'iron.toml: {key} = {self.toml[key]}'

    def edit_flags(self):
        self.flags = self.rng.choice([[], ['--release'], ['--borrow-check=strict'], ['--no-borrow-check'],
                                      ['--warnings-as-errors'], ['--check-overflow'], ['--no-check-overflow']])
        return f'flags: {self.flags}'

    def edit_env(self):
        self.env = self.rng.choice([{}, {'IRON_CFLAGS': '-DEXTRA=1 -O1'}, {'IRON_CFLAGS': '-O0'},
                                    {'IRON_CC_FLAGS': '-fno-inline'}, {'SOME_VARIABLE': '1'},
                                    {'CPATH': str(self.dir)}])
        return f'environment: {self.env}'

    def edit_file_set(self):
        more = self.dir / 'src' / 'more.iron'
        if more.exists():
            more.unlink()
            return 'source: removed'
        more.write_text(extra(3, self.rng.randrange(9), 2))
        return 'source: added'

    def edit_mtime(self):
        os.utime(self.dir / 'src/main.iron')
        return 'time stamp'

    def kept(self, ext):
        return sorted((self.dir / 'target/.iron-cache/results').glob('*' + ext))

    def edit_entry(self):
        files = self.kept('.r') + self.kept('.bin')
        if not files:
            return 'no entry'
        what = self.rng.choice(['flip', 'cut', 'remove', 'empty'])
        for f in files:
            data = bytearray(f.read_bytes())
            if what == 'remove' or not data:
                f.unlink()
                continue
            # A new file: a running test program may be a link to this one.
            f.unlink()
            if what == 'flip':
                data[self.rng.randrange(len(data))] ^= 1 << self.rng.randrange(8)
            elif what == 'cut':
                del data[self.rng.randrange(len(data)):]
            else:
                data = b''
            f.write_bytes(data)
            f.chmod(0o755)
        return f'entries: {what}'

    def edit_program(self):
        p = self.dir / 'target' / 'pkg'
        if not p.exists():
            return 'no program'
        what = self.rng.choice(['remove', 'replace', 'not executable'])
        if what == 'remove':
            p.unlink()
        elif what == 'replace':
            p.unlink()
            p.write_text('#!/bin/sh\necho other\n')
            p.chmod(0o755)
        else:
            p.chmod(0o644)
        return f'program: {what}'

    def edit_back(self):
        self.write('src/main.iron', self.main)
        self.write('src/extra.iron', extra(1, 3, 1))
        self.write('src/note.txt', 'one')
        self.flags, self.env = [], {}
        return 'back to the start'


def compare(pkg, history, counts):
    for cmd in ('check', 'build', 'test'):
        code, text, trace = pkg.run(cmd)
        used = 'used' in trace
        built = (pkg.dir / 'target/pkg').read_bytes() if cmd == 'build' and code == 0 else None
        counts['used'] += used
        got = (code, text, pkg.program() if cmd == 'build' and code == 0 else None)
        runnable = os.access(pkg.dir / 'target/pkg', os.X_OK)
        # Once more with nothing changed: a result that was kept is used.
        code2, text2, trace2 = pkg.run(cmd)
        again = (code2, text2, pkg.program() if cmd == 'build' and code2 == 0 else None)
        if 'kept' in trace and 'used' not in trace2:
            sys.exit(f'FAIL: {cmd}: the kept result is not used\n' + '\n'.join(history + trace2))
        if cmd != 'test' and code == 0 and not used and 'kept' not in trace:
            sys.exit(f'FAIL: {cmd}: the result is not kept\n' + '\n'.join(history + trace))
        if built and 'used' in trace2 and built != (pkg.dir / 'target/pkg').read_bytes():
            sys.exit('FAIL: build: the program changed with nothing changed')
        code3, text3, trace3 = pkg.fresh(cmd, everything=counts['runs'] % 7 == 0)
        fresh = (code3, text3, pkg.program() if cmd == 'build' and code3 == 0 else None)
        if 'used' in trace3:
            sys.exit(f'FAIL: {cmd}: a kept result was used where there is none')
        for name, r in (('first', got), ('second', again)):
            if r != fresh:
                print('\n'.join(history))
                print(f'--- {name} run (used: {used})\n{r[0]} {r[2]}\n{r[1]}')
                print(f'--- fresh run\n{fresh[0]} {fresh[2]}\n{fresh[1]}')
                sys.exit(f'FAIL: {cmd}: a stored result differs from a fresh one')
        if cmd == 'build' and code == 0 and not runnable:
            sys.exit('FAIL: build: the program cannot be run\n' + '\n'.join(history))
        counts['runs'] += 1


def expect(what, pkg, cmd, *more, used):
    code, text, trace = pkg.run(cmd, *more)
    if code or ('used' in trace) != used:
        sys.exit(f'FAIL: {what}: the kept result is {"not " if used else ""}used\n{text}{trace}')


OVERFLOW = """func bump(n: Int, by: Int) -> Int { return n + by }

func main() {
    println("{bump(9223372036854775807, 1)}")
}

test "bump" {
    assert(bump(9223372036854775807, 1) < 0)
}
"""


def overflow(iron, where):
    """A build that checks integer overflow and one that does not never use
    each other's result (#3613), whichever was made first and whether a flag
    or iron.toml says it."""
    for first in (False, True):
        pkg = Package(iron, where / f'overflow_{first}', OVERFLOW, random.Random(1))
        exe = pkg.dir / 'target' / 'pkg'
        for cmd in ('build', 'test') if sys.platform == 'linux' else ('test',):
            for by_file, checked, again in itertools.product((False, True), (first, not first, first), (False, True)):
                pkg.flags = [] if by_file else ['--check-overflow' if checked else '--no-check-overflow']
                pkg.toml['check_overflow'] = ('on' if checked else 'off') if by_file else None
                pkg.write_toml()
                code, text, trace = pkg.run(cmd)
                what = f'{cmd}, checked: {checked}, by iron.toml: {by_file}, again: {again}'
                # The result of a test that failed is not kept.
                if again and 'used' not in trace and (cmd == 'build' or not checked):
                    sys.exit(f'FAIL: {what}: the kept result is not used\n{text}{trace}')
                if cmd == 'build':
                    if code:
                        sys.exit(f'FAIL: {what}: exit {code}\n{text}{trace}')
                    r = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                    code, text = r.returncode, r.stdout
                if (code != 0) != checked or ('integer overflow' in text) != checked:
                    sys.exit(f'FAIL: {what}: exit {code}\n{text}{trace}')


def fixed(iron, where):
    """What the random edits do not reach: files that appear where the C
    compiler and the linker look first, and the switches."""
    pkg = Package(iron, where, 'func main() {\n    println("{extra_1(1)}")\n}\n', random.Random(1))
    first = where / 'first'
    first.mkdir()
    for cmd in ('check', 'build', 'test'):
        expect('the first run', pkg, cmd, used=False)
        expect('nothing changed', pkg, cmd, used=True)
        for name in ('IRON_NO_CACHE', 'IRON_NO_C_CACHE'):
            env = dict(os.environ, IRON_RESULT_CACHE_TRACE='1', **{name: '1'})
            r = subprocess.run([iron, cmd], cwd=where, env=env, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True)
            if r.returncode or 'result cache:' in r.stdout:
                sys.exit(f'FAIL: {cmd} with {name}: a kept result is in use\n{r.stdout}')
        for flag in ('--no-cache', '--no-borrow-cache'):
            code, text, trace = pkg.run(cmd, flag)
            if code or trace:
                sys.exit(f'FAIL: {cmd} {flag}: a kept result is in use\n{text}{trace}')
    if sys.platform != 'linux':
        return   # a build is kept on Linux only
    pkg.env = {'CPATH': str(first)}
    expect('a new include path', pkg, 'build', used=False)
    expect('the same include path', pkg, 'build', used=True)
    (first / 'stdio.h').write_text('#include_next <stdio.h>\n')
    expect('a header that is found first', pkg, 'build', used=False)
    (first / 'stdio.h').unlink()
    pkg.env, pkg.flags = {}, [f'-L{first}']
    expect('a new library path', pkg, 'build', used=False)
    expect('the same library path', pkg, 'build', used=True)
    (first / 'libpthread.a').write_bytes(b'!<arch>\n')
    expect('a library that is found first', pkg, 'build', used=False)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('iron')
    ap.add_argument('corpus', type=pathlib.Path)
    ap.add_argument('--packages', type=int, default=4)
    ap.add_argument('--steps', type=int, default=12)
    ap.add_argument('--seed', type=int, default=3515)
    ap.add_argument('--sanitized', action='store_true',
                    help='the compiler is a sanitizer build made with -DIRON_RESULT_CACHE_SANITIZED')
    a = ap.parse_args()
    why = None if a.sanitized else no_cache_here(a.iron)
    if why:
        print(f'command_cache edits OK (skipped: {why})')
        return
    os.environ['IRON_BORROW_CACHE_MIN_FUNCS'] = '0'
    rng = random.Random(a.seed)
    programs = sorted(p for p in a.corpus.rglob('*.iron')
                      if re.search(r'^func main\(\)', p.read_text(errors='replace'), re.M))
    counts = {'used': 0, 'runs': 0}
    iron = os.path.abspath(a.iron)
    if subprocess.run([iron, '--version'], stdout=subprocess.DEVNULL).returncode:
        sys.exit('FAIL: iron does not run')
    with tempfile.TemporaryDirectory(prefix='iron-command-cache-') as tmp:
        fixed(iron, pathlib.Path(tmp).resolve() / 'pkg')
        overflow(iron, pathlib.Path(tmp).resolve())
    for source in rng.sample(programs, min(a.packages, len(programs))):
        with tempfile.TemporaryDirectory(prefix='iron-command-cache-') as tmp:
            pkg = Package(iron, pathlib.Path(tmp).resolve() / 'pkg', source.read_text(), rng)
            history = [f'{source} (seed {a.seed})']
            compare(pkg, history, counts)
            for _ in range(a.steps):
                history.append(pkg.edit())
                compare(pkg, history, counts)
    print(f'command_cache edits OK: {counts["runs"]} results compared, {counts["used"]} kept ones used '
          'after an edit')


if __name__ == '__main__':
    main()
