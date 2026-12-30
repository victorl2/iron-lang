#!/usr/bin/env python3
"""A function value that is stored in the lock or the channel it captured ends
with it (#2932). Each has a reference to the other, so neither ended once the
program had let go of both.

One function for each way the two are made and let go, with the `drop` lines
it must have printed when it ends, and no block left and no invalid access
under valgrind (skipped when it is not installed).

  closure_in_its_lock.py IRONC [--keep DIR]
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PRELUDE = '''object Res {
    val n: Int
    val text: String
    init(n: Int) {
        self.n = n
        self.text = "the text of a value on the heap, number {n}"
    }
    drop { println("drop {self.n}") }
}
func plain() -> Int { return 0 }
'''

# name: (body, values that end in it). LOCK, SET and GET are filled in for a
# Mutex and an RWLock.
LOCKS = {
    'stored': ('''val r = shared Res(1)
    val m = LOCK(plain)
    m.SET(func() -> Int { val g = m.GET
        return r.n })''', 1),
    'bound_first': ('''val r = shared Res(1)
    val m = LOCK(plain)
    val f = func() -> Int { val g = m.GET
        return r.n }
    m.SET(f)''', 1),
    'bound_first_and_copied': ('''val r = shared Res(1)
    val m = LOCK(plain)
    val f = func() -> Int { val g = m.GET
        return r.n }
    val h = f
    m.SET(f)
    m.SET(h)''', 1),
    'replaced': ('''val r = shared Res(1)
    val m = LOCK(plain)
    m.SET(func() -> Int { val g = m.GET
        return r.n })
    m.SET(plain)''', 1),
    'read_and_called': ('''val r = shared Res(1)
    val m = LOCK(plain)
    m.SET(func() -> Int { if r.n < 0 { val g = m.GET }
        return r.n })
    val f = m.GET.get()
    println("{f()}")''', 1),
    'returned': ('''val f = made_NAME()
    println("{f()}")''', 1),
    'in_loop': ('''for i in range(3) {
        val r = shared Res(i)
        val m = LOCK(plain)
        m.SET(func() -> Int { val g = m.GET
            return r.n })
        if i == 1 { continue }
    }''', 3),
    'in_task': ('''val r = shared Res(1)
    val m = LOCK(plain)
    val t = spawn("t") {
        m.SET(func() -> Int { val g = m.GET
            return r.n })
        return 1
    }
    println("{await t}")''', 1),
}
MADE = '''func made_NAME() -> func() -> Int {
    val r = shared Res(1)
    val m = LOCK(plain)
    val f = func() -> Int { if r.n < 0 { val g = m.GET }
        return r.n }
    m.SET(f)
    return f
}
'''
CHANNELS = {
    'sent': ('''val r = shared Res(1)
    val c = Channel[func() -> Int](4)
    val len = 4
    c.send(func() -> Int { if len < 0 { c.close() }
        return r.n })''', 1),
    'sent_three': ('''val r = shared Res(1)
    val s = shared Res(2)
    val c = Channel[func() -> Int](4)
    val len = 4
    c.send(func() -> Int { if len < 0 { c.close() }
        return r.n })
    c.send(plain)
    c.send(func() -> Int { return s.n })
    c.send(func() -> Int { if len < 0 { c.close() }
        return s.n })''', 2),
    'sent_bound': ('''val r = shared Res(1)
    val c = Channel[func() -> Int](4)
    val len = 4
    val f = func() -> Int { if len < 0 { c.close() }
        return r.n }
    val g = func() -> Int { if len < 0 { c.close() }
        return r.n + 1 }
    c.send(f)
    c.send(g)''', 1),
    'received': ('''val r = shared Res(1)
    val c = Channel[func() -> Int](4)
    val len = 4
    c.send(func() -> Int { if len < 0 { c.close() }
        return r.n })
    val f = c.recv()
    println("{f()}")''', 1),
    'sent_by_task': ('''val r = shared Res(1)
    val c = Channel[func() -> Int](4)
    val len = 4
    val t = spawn("t") {
        c.send(func() -> Int { if len < 0 { c.close() }
            return r.n })
        return 1
    }
    println("{await t}")''', 1),
}


def program():
    out, calls, want = [PRELUDE], [], {}
    for name, lock, put, get in (('mutex', 'Mutex', 'lock().set', 'lock()'),
                                 ('rwlock', 'RWLock', 'write().set', 'read()')):
        def fill(text):
            return (text.replace('LOCK', lock).replace('SET', put)
                    .replace('GET', get).replace('NAME', name))
        out.append(fill(MADE))
        for way, (body, ends) in LOCKS.items():
            want[name + '_' + way] = ends
            out.append('func %s_%s() {\n    %s\n}\n' % (name, way, fill(body)))
    for way, (body, ends) in CHANNELS.items():
        want['channel_' + way] = ends
        out.append('func channel_%s() {\n    %s\n}\n' % (way, body))
    for way in want:
        calls.append('    %s()\n    println("end %s")' % (way, way))
    return '\n'.join(out) + 'func main() {\n' + '\n'.join(calls) + '\n}\n', want


def main():
    ironc = str(Path(sys.argv[1]).resolve())
    keep = sys.argv[sys.argv.index('--keep') + 1] if '--keep' in sys.argv else None
    valgrind = shutil.which('valgrind')
    failed = 0
    text, want = program()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(keep or tmp)
        work.mkdir(parents=True, exist_ok=True)
        src = work / 'closure_in_its_lock.iron'
        src.write_text(text)
        # (The strict checker refuses the channels, E0377.)
        for mode in ('on', 'off'):
            exe = work / ('closure_in_its_lock_' + mode)
            r = subprocess.run([ironc, 'build', '--borrow-check=' + mode, str(src), '-o', str(exe)],
                               capture_output=True, text=True)
            if r.returncode:
                print('FAIL (%s): does not build\n%s' % (mode, r.stderr[:3000]))
                failed += 1
                continue
            cmd = [str(exe)]
            if valgrind:
                cmd = [valgrind, '-q', '--leak-check=full', '--error-exitcode=9',
                       '--errors-for-leak-kinds=definite,indirect'] + cmd
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode:
                print('FAIL (%s): exit %d\n%s' % (mode, r.returncode, r.stderr[:3000]))
                failed += 1
            drops, got = 0, {}
            for line in r.stdout.split('\n'):
                if line.startswith('drop '):
                    drops += 1
                elif line.startswith('end '):
                    got[line[4:]], drops = drops, 0
            for way in want:
                if got.get(way) != want[way]:
                    print('FAIL %s (%s): %s `drop` blocks run, expected %d'
                          % (way, mode, got.get(way), want[way]))
                    failed += 1
    print('closure_in_its_lock: %d ways, %d failed%s'
          % (len(want), failed, '' if valgrind else ' (no valgrind)'))
    return 1 if failed else 0


sys.exit(main())
