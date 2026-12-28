#!/usr/bin/env python3
"""Every source of the compiler that reads a file, asks the file system or
starts a program includes util/io_record.h after its other headers, so the
result cache (src/cli/result_cache.h) knows of it.

Usage: sources.py REPO
"""
import pathlib, re, sys

CALLS = r'(?<![\w.>])(fopen|freopen|stat|lstat|fstatat|access|faccessat|opendir|scandir|glob|nftw|ftw|open|openat|creat|' \
        r'popen|system|fork|vfork|exec[lv]p?e?|posix_spawnp?|dlopen|mmap|getrandom|arc4random)\s*\('
# What the header turns into recorded calls; anything else has no wrapper.
WRAPPED = {'fopen', 'stat', 'access', 'opendir', 'open', 'popen', 'posix_spawn', 'posix_spawnp', 'dlopen'}
# Sources that are not recorded, and why that is right.
EXEMPT = {
    'src/cli/cc_cache.c': 'a cache with keys of its own; result_cache.c takes what its objects were made from',
    'src/cli/result_cache.c': 'the recorder',
    'src/cli/fmt.c': '`fmt` has no kept result',
}
DIRS = ('analyzer', 'comptime', 'hir', 'lir', 'parser', 'lexer', 'diagnostics', 'cli', 'util')


def strip(text):
    """The code without comments and string literals, line by line."""
    def blank(m):
        return re.sub(r'[^\n]', ' ', m.group(0)) if m.group(0)[0] == '/' else '""'
    return re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"', blank, text, flags=re.S)


def main():
    root = pathlib.Path(sys.argv[1])
    bad, seen = [], 0
    for d in DIRS:
        for path in sorted((root / 'src' / d).rglob('*.c')):
            name = path.relative_to(root).as_posix()
            raw = path.read_text(errors='replace')
            code = strip(raw)
            # A function of the source's own with the same name is not the C library's.
            own = set(re.findall(r'^static [^;{(]*\b(\w+)\s*\(', code, re.M))
            calls = [(m.group(1), code.count('\n', 0, m.start()) + 1) for m in re.finditer(CALLS, code)
                     if m.group(1) not in own]
            if not calls or name in EXEMPT:
                continue
            seen += 1
            includes = [m.start() for m in re.finditer(r'^\s*#\s*include\b', code, re.M)]
            ours = raw.find('#include "util/io_record.h"')
            if ours < 0:
                bad.append(f'{name}:{calls[0][1]}: calls {calls[0][0]}() without util/io_record.h')
            elif any(i > ours + 1 for i in includes):
                bad.append(f'{name}: util/io_record.h is not the last header')
            for call, line in calls:
                if call not in WRAPPED:
                    bad.append(f'{name}:{line}: {call}() has no recorded form in util/io_record.h')
    if not seen:
        bad.append('no source found: is this the repository?')
    if bad:
        sys.exit('FAIL: the result cache would not know of these:\n  ' + '\n  '.join(bad))
    print(f'command_cache sources OK: {seen} sources')


if __name__ == '__main__':
    main()
