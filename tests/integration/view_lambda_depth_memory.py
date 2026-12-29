#!/usr/bin/env python3
"""Lambdas called inside lambdas under a live view: the memory of the check
does not grow with the depth (#2639).

The view rules read a lambda where it is called, and a lambda that changes
what the pass before it saw is read again, so the time doubles with each
level (#2085). The states of those readings were kept until the function
had been read, so the memory doubled too: 330 MB at 14 levels and the
whole machine at 18, in a function body and, once the initializer of a
global was read as one, there. Each reading now gives its memory back.

Four programs (the lambda bound to a `val` and called, or written as the
argument of a call; in the initializer of a global or in a function), each
checked at two depths with the borrow checker off and on: the peak memory
at the deeper one is at most 1.5 times that of the shallower one plus
8 MB. Without the fix it is about 8 times.

Usage: view_lambda_depth_memory.py IRONC WORKDIR
"""
import os
import subprocess
import sys

SHALLOW, DEEP = 9, 12
HEAD = [
    'func name(i: Int) -> String { return "name number {i} long enough for the heap" }',
    'var xs: [String] = [name(1), name(2)]',
    'func grow() { for i in range(100) { xs.push(name(i)) } }',
    'func run(h: func() -> Void) { h() }',
]


def program(depth, bound, in_global):
    body = 'grow()'
    for i in range(depth):
        if bound:
            body = ('val g%d: func() -> Void = func() { %s }\n val v%d = xs.view()\n g%d()\n'
                    ' println(v%d[0])' % (i, body, i, i, i))
        else:
            body = 'val v%d = xs.view()\n run(func() { %s })\n println(v%d[0])' % (i, body, i)
    head = 'val f: func() -> Void = func() {' if in_global else 'func f() {'
    return '\n'.join(HEAD + ['%s %s }' % (head, body), 'func main() { f() }']) + '\n'


def peak_kb(ironc, path, mode):
    cmd = [ironc, 'check'] + ([mode] if mode else []) + [path]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _, status, usage = os.wait4(proc.pid, 0)
    proc.returncode = os.waitstatus_to_exitcode(status)
    # A verdict, not a crash: 0 or 1.
    if proc.returncode not in (0, 1):
        return None
    # Linux counts in KB, macOS in bytes.
    return usage.ru_maxrss // (1024 if sys.platform == 'darwin' else 1)


def main():
    ironc, work = sys.argv[1], sys.argv[2]
    with open(ironc, 'rb') as f:
        image = f.read()
    if b'__asan_init' in image or b'__tsan_init' in image:
        # A sanitizer keeps freed memory back; the peak says nothing there.
        print('view lambda depth memory: SKIPPED (sanitizer build)')
        return 0
    os.makedirs(work, exist_ok=True)
    fail = 0
    count = 0
    for bound in (True, False):
        for in_global in (True, False):
            name = '%s_%s' % ('bound' if bound else 'given', 'global' if in_global else 'function')
            paths = {}
            for depth in (SHALLOW, DEEP):
                paths[depth] = os.path.join(work, '%s_%d.iron' % (name, depth))
                with open(paths[depth], 'w') as f:
                    f.write(program(depth, bound, in_global))
            for mode in ('--borrow-check=off', '--borrow-check=on'):
                low = peak_kb(ironc, paths[SHALLOW], mode)
                high = peak_kb(ironc, paths[DEEP], mode)
                count += 1
                label = '%s %s' % (name, mode or 'default')
                if low is None or high is None:
                    print('FAIL %s: the compiler gave no verdict' % label)
                    fail = 1
                elif high > low * 3 // 2 + 8192:
                    print('FAIL %s: %d KB at %d levels, %d KB at %d' % (label, low, SHALLOW, high, DEEP))
                    fail = 1
                else:
                    print('ok   %s: %d KB at %d levels, %d KB at %d' % (label, low, SHALLOW, high, DEEP))
    print('view lambda depth memory: %d comparisons' % count)
    if count != 8:
        print('FAIL: %d comparisons, want 8' % count)
        fail = 1
    return fail


if __name__ == '__main__':
    sys.exit(main())
