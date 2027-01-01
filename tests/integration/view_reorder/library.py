#!/usr/bin/env python3
"""The cells of matrix.py with the values and the change in a library (#3081).

The program holds the view and pins it; the library, compiled by itself, knows
of no view and makes the change. Each source is a global of one library, and
the program is built against its archive and its stub: it calls the function
that makes the change by its name (`named`: an error of a default check when
the change ends the view) and through a function value (`value`: built with
--borrow-check=off, it stops).

Usage: library.py BUILD_DIR [-j N]
"""
import os
import re
import shutil
import sys
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor

import matrix

# (A library has no prelude, where a StringBuilder and `sort_by` come from, and a
# list kept in columns that a library and its program both use does not link yet.)
SOURCES = {k: (*v[:4], {c: does for c, does in v[4].items() if c != 'sort_by'})
           for k, v in matrix.SOURCES.items()
           if k not in matrix.SETUP and 'columns' not in k}


def run(cmd, **kw):
    return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, errors='replace', timeout=300, **kw)


def of(text, source):
    """The text with the globals `g` and `h` of the source under its own names."""
    return re.sub(r'(?<![\w.])([gh])(?=\b)', lambda m: f'{m.group(1)}_{source}', text)


def library():
    head = re.sub(r'^object Built.*?^}\n', '', matrix.HEAD, flags=re.M | re.S)
    out = [re.sub(r'^(object|func|enum) ', r'pub \1 ', head, flags=re.M)]
    out[0] = re.sub(r'^(    )(val|var|init)\b(?=.*)', r'\1pub \2', out[0], flags=re.M)
    out[0] = re.sub(r'pub (var xs: \[String; <=3\] = \[\])', r'\1', out[0])
    out[0] = re.sub(r'\{ val xs', '{ pub val xs', out[0])
    for source, (decl, _, _, _, changes) in SOURCES.items():
        out.append(re.sub(r'^var', 'pub var', of(decl, source), flags=re.M))
        for change, (body, _) in changes.items():
            lines = '\n    '.join(matrix.split(body))
            out.append(f'pub func {source}_{change}() {{\n    {of(lines, source)}\n}}')
    out.append('pub func run(f: func() -> Void) { f() }\n')
    return '\n'.join(out)


def main():
    build = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    ironc = os.path.join(build, 'ironc')
    if not shutil.which('valgrind'):
        print('view_reorder_library SKIPPED (no valgrind)')
        return
    with tempfile.TemporaryDirectory(prefix='iron-view-reorder-') as work:
        books = os.path.join(work, 'books')
        os.makedirs(os.path.join(books, 'src'))
        with open(os.path.join(books, 'iron.toml'), 'w') as f:
            f.write('[package]\nname = "books"\nversion = "0.1.0"\ntype = "lib"\n')
        with open(os.path.join(books, 'src', 'lib.iron'), 'w') as f:
            f.write(library())
        env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'], IRON_OFFLINE='1')
        p = run([os.path.join(build, 'iron'), 'build'], cwd=books, env=env)
        stub_path = os.path.join(books, 'target', 'books.iron-stub')
        if p.returncode or not os.path.exists(stub_path):
            sys.exit(f'FAIL: the library does not build\n{p.stdout}')
        with open(stub_path) as f:
            stub = f.read()

        def one(cell):
            source, change, route = cell
            _, make, (_, read), want, changes = matrix.SOURCES[source]
            ends = changes[change][1]
            name = '_'.join(cell)
            packed, exe = os.path.join(work, name + '.packed.iron'), os.path.join(work, name)
            does = f'{source}_{change}'
            how = f'{does}()' if route == 'named' else f'hold({does})'
            held = f'val v = {of(make, source)}\n    println({read})\n'
            body = (f'func hold(f: func() -> Void) {{\n    {held}    run(f)\n    println({read})\n}}\n'
                    f'func main() {{\n    val hs: [func(func() -> Void) -> Void] = [hold]\n'
                    f'    hs[0]({does})\n}}\n' if route == 'value' else
                    f'func main() {{\n    {held}    {how}\n    println({read})\n}}\n')
            with open(packed, 'w') as f:
                f.write(f'-- @file: "books.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n'
                        f'{stub}-- @file: "app.iron" @line: 1\n{body}')
            if route == 'named':
                c = run([ironc, 'check', '--packed-source', packed], env=env)
                codes = set(re.findall(r'error\[(E\d+)\]', c.stdout))
                if codes != ({'E0377'} if ends else set()):
                    return f'{name}: expected {"E0377" if ends else "no error"}, got {sorted(codes)}\n{c.stdout[-900:]}'
                return None
            b = run([ironc, 'build', '--borrow-check=off', '--packed-source', packed, '-L' + os.path.join(books, 'target'),
                     '-lbooks', '-o', exe], cwd=work, env=env)
            if b.returncode:
                return f'{name}: does not build\n{b.stdout[-900:]}'
            r = run(['sh', '-c', 'ulimit -c 0; exec valgrind -q --error-exitcode=77 "$0"', exe])
            os.unlink(exe)
            if re.search(r'Invalid (read|write)', r.stdout):
                return f'{name}: reads freed memory\n{r.stdout[-900:]}'
            stops = ends is True
            if (matrix.STOP in r.stdout) != stops or (r.returncode == 0) == stops:
                return f'{name}: exit {r.returncode}, expected it to {"stop" if stops else "run"}\n{r.stdout[-600:]}'
            if not stops and [r.stdout.splitlines()[0], r.stdout.splitlines()[-1]] != [want, want]:
                return f'{name}: printed {r.stdout!r}, expected {want!r} twice'
            return None

        cells = [(s, c, r) for s, v in SOURCES.items() for c in v[4] for r in ('named', 'value')]
        with ThreadPoolExecutor(jobs) as pool:
            bad = [b for b in pool.map(one, cells) if b]
    if bad:
        sys.exit('\n'.join(['FAIL', *bad]))
    print(f'view_reorder_library OK ({len(cells)} programs)')


if __name__ == '__main__':
    main()
