#!/usr/bin/env python3
"""What a build reads, as the kernel saw it, is in the kept result.

Builds a package under strace with cold caches and compares every file the
compiler, clang and the linker opened, and every header and library they
looked for and did not find, with the lines of the entry
(src/cli/result_cache.c). A file that was opened and is not an input of the
entry has to be of a kind that cannot change the result; each kind is
listed below with its reason.

Usage: inputs.py IRON_BIN      (skipped without a working strace)
"""
import os, pathlib, re, shutil, subprocess, sys, tempfile

from edits import no_cache_here

OK = 'command_cache inputs OK'


def main():
    iron = os.path.abspath(sys.argv[1])
    why = no_cache_here(iron)
    if why:
        print(f'{OK} (skipped: {why})')
        return
    if sys.platform != 'linux' or not shutil.which('strace') or \
            subprocess.run(['strace', '-f', '-o', '/dev/null', 'true'], stderr=subprocess.DEVNULL).returncode:
        print(f'{OK} (skipped: no strace)')
        return
    with tempfile.TemporaryDirectory(prefix='iron-command-inputs-') as tmp:
        tmp = pathlib.Path(tmp).resolve()
        pkg = tmp / 'pkg'
        (pkg / 'src').mkdir(parents=True)
        (tmp / 'tmp').mkdir()
        (pkg / 'iron.toml').write_text('[package]\nname = "pkg"\nversion = "0.1.0"\nborrow_check = "on"\n')
        (pkg / 'src/note.txt').write_text('note')
        (pkg / 'src/other.iron').write_text('pub func other() -> Int { return 4 }\n')
        (pkg / 'src/main.iron').write_text(
            'import time\nimport net\nval NOTE: String = comptime read_file("note.txt")\n'
            'func main() {\n    println("{NOTE} {other()}")\n}\n')
        env = {k: v for k, v in os.environ.items()
               if k not in ('IRON_NO_CACHE', 'IRON_NO_C_CACHE', 'IRON_BUILD_KEY_FILE', 'IRON_BUILD_KEY_DIR')}
        env.update(IRON_CACHE_DIR=str(tmp / 'cache'), TMPDIR=str(tmp / 'tmp'), IRON_RESULT_CACHE_TRACE='1',
                   IRON_BORROW_CACHE_MIN_FUNCS='0')
        for cmd in ('check', 'build'):
            one(iron, cmd, pkg, tmp, env)
    print(f'{OK}')


def one(iron, cmd, pkg, tmp, env):
    kept = pkg / 'target/.iron-cache/results'
    shutil.rmtree(kept, ignore_errors=True)
    logs = tmp / 'logs'
    shutil.rmtree(logs, ignore_errors=True)
    logs.mkdir()
    # -ff: a file for each process and thread, so no line is cut in two.
    r = subprocess.run(['strace', '-ff', '-y', '-s', '4096', '-o', logs / 'p', '-e',
                        'trace=open,openat,openat2,execve,execveat,stat,lstat,newfstatat,statx,access,'
                        'faccessat,faccessat2,readlink,readlinkat', iron, cmd],
                       cwd=pkg, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode or 'result cache: kept' not in r.stdout:
        sys.exit(f'FAIL: {cmd}: no result was kept\n{r.stdout}')
    entries = list(kept.glob('*.r'))
    read, absent, listed, programs = set(), set(), set(), set()
    for line in entries[0].read_text(errors='replace').splitlines():
        kind, _, rest = line.partition(' ')
        if kind == 'F':
            read.add(os.path.realpath(rest[65:]))
        elif kind == 'I':
            programs.add(os.path.realpath(rest.split(' ', 4)[-1]))
        elif kind == 'N':
            absent.add(os.path.normpath(rest))
        elif kind == 'L':
            listed.add(os.path.normpath(rest[65:]))
    bad = set()
    opened = 0
    lines = [(int(f.suffix[1:]), line) for f in sorted(logs.iterdir(), key=lambda f: int(f.suffix[1:]))
             for line in f.read_text(errors='replace').splitlines()]
    for pid, line in lines:
        m = re.match(r'()(\w+)\((?:AT_FDCWD(?:<([^>]*)>)?, |(\d+)<([^>]*)>, )?"((?:[^"\\]|\\.)*)"(.*)$', line)
        if not m:
            continue
        _, call, at, _, dir_at, path, rest = m.groups()
        base = at or dir_at or str(pkg)
        path = os.path.normpath(os.path.join(base, path))
        found = not re.search(r'= -1 (ENOENT|ENOTDIR)', rest)
        if call.startswith('exec'):
            if found and os.path.basename(path) not in ('iron', 'ironc') and \
                    os.path.realpath(path) not in programs:
                bad.add(f'ran {path}')
            continue
        p = pathlib.Path(path)
        real = os.path.realpath(path)
        if call.startswith('open') and found and '= -1' not in rest:
            if 'O_WRONLY' in rest or 'O_RDWR' in rest or 'O_DIRECTORY' in rest:
                continue
            opened += 1
            if real in read or real in programs or p.is_dir():
                continue
            if any(real.startswith(x) for x in (
                    '/proc/', '/sys/', '/dev/',             # the process itself, the processor count
                    str(tmp / 'cache'), str(tmp / 'tmp'),   # the C object cache and this build's own files
                    str(pkg / 'target/.iron-cache'))):      # the borrow-check results
                continue
            # The package as `iron` packs it, before the compiler runs: its
            # result is the packed file, which is an input.
            if real.startswith(str(pkg) + '/') and pid == lines[0][0] and \
                    (p.suffix == '.iron' or p.name == 'iron.toml'):
                continue
            # The loader's libraries of ironc are in the key; those of clang
            # and the linker come with the program.
            if re.search(r'\.so(\.\d+)*$', real) or real == '/etc/ld.so.cache':
                continue
            if 'locale' in real or 'gconv' in real or real.endswith('.mo'):
                continue                                     # messages; LANG and LC_* are in the key
            if real in (str(pkg / 'target/pkg'),) or re.search(r'/pkg\.\d+\.(tmp|d)$', real) or \
                    real.endswith('.link'):
                continue                                     # what it made
            if real in ('/etc/lsb-release', '/etc/os-release', '/usr/lib/os-release', '/etc/debian_version',
                        '/etc/redhat-release'):
                continue                                     # clang's: in the driver's answer (line C)
            if re.search(r'/iron_\w{6}\.c$', real):
                continue                                     # the generated C
            bad.add(f'read {path}')
        elif not found and re.search(r'\.(h|a|so|cfg|iron|toml)$', path):
            if path in absent or os.path.dirname(path) in listed or '.iron-cache' in path or \
                    path.startswith((str(tmp / 'cache'), str(tmp / 'tmp'))) or '.so' in path:
                continue
            if path.endswith('.cfg'):
                continue                                     # clang's: in the driver's answer (line C)
            if pid == lines[0][0] and str(pkg) in path:
                continue                                     # `iron`, which always runs
            # Below a directory that is not there itself.
            if any(str(d) in absent or os.path.dirname(d) in listed for d in pathlib.Path(path).parents):
                continue
            bad.add(f'looked for {path}')
    if bad:
        sys.exit(f'FAIL: {cmd}: not in the kept result:\n  ' + '\n  '.join(sorted(bad)))
    print(f'{cmd}: {opened} files opened, {len(read)} inputs, {len(absent)} absent paths')


if __name__ == '__main__':
    main()
