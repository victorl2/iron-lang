#!/usr/bin/env python3
"""A closure that stores or sends itself through the lock or the channel it
captured, while another thread lets its last copy of it go (#2932).

The thread that lets go finds two shares of the closure, its own and the one
that runs. The closure stores itself in between: what it stored must still be
there. A channel whose queue was emptied left the receiver waiting for ever,
and a lock whose value was taken out was called through a null function.

One program with many rounds for each kind of handle: as it is,
under the thread sanitizer and under the address sanitizer. A build that the
C compiler cannot make or run is named and left out.

  closure_stores_itself.py IRONC [--rounds N] [--keep DIR]
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

PROGRAM = '''
func plain(k: Int) -> Int { return -1 }

object Slot {
    var run: func(Int) -> Int
    init() { self.run = plain }
}

// run(0) stores the closure through the handle, run(1) reads it back and
// calls it, run(2) answers 7, run(3) takes it out. Nothing but the closure has the handle.
func on_mutex() -> shared Slot {
    val s = shared Slot()
    val m = Mutex(plain)
    s.run = func(k: Int) -> Int {
        if k == 0 { m.lock().set(s.run) }
        if k == 3 { m.lock().set(plain) }
        if k == 1 {
            val g = m.lock().get()
            return g(2)
        }
        return 7
    }
    return s
}

func on_rwlock() -> shared Slot {
    val s = shared Slot()
    val m = RWLock(plain)
    s.run = func(k: Int) -> Int {
        if k == 0 { m.write().set(s.run) }
        if k == 3 { m.write().set(plain) }
        if k == 1 {
            val g = m.read().get()
            return g(2)
        }
        return 7
    }
    return s
}

func on_channel() -> shared Slot {
    val s = shared Slot()
    val c = Channel[func(Int) -> Int](4)
    s.run = func(k: Int) -> Int {
        if k == 0 { c.send(s.run) }
        if k == 1 {
            val g = c.recv()
            return g(2)
        }
        return 7
    }
    return s
}

// Lets the last copy that this task has of each function go.
func let_go(box: Channel[func(Int) -> Int], rounds: Int) -> Int {
    var sum = 0
    for i in range(rounds) {
        val f = box.recv()
        sum += f(2)
    }
    return sum
}

// Each round the task gets a copy of the closure and lets it go while the
// closure stores itself, a little later each time.
func race(s: shared Slot, rounds: Int) -> Int {
    val box = Channel[func(Int) -> Int](1)
    val t = spawn("let go") { return let_go(box, rounds) }
    var wrong = 0
    for i in range(rounds) {
        box.send(s.run)
        var wait = 0
        for j in range(i % 256) { wait = wait ^ (j * i) }
        if wait == -1 { println("never") }
        s.run(0)
        if s.run(1) != 7 { wrong += 1 }
        s.run(3)
    }
    if await t != rounds * 7 { wrong += 1 }
    s.run = plain
    return wrong
}

func main(args: [String]) {
    val rounds = args[0].to_int_or(1000)
    println("mutex {race(on_mutex(), rounds)}")
    println("rwlock {race(on_rwlock(), rounds)}")
    println("channel {race(on_channel(), rounds)}")
}
'''.lstrip().replace('// ', '-- ')
EXPECTED = 'mutex 0\nrwlock 0\nchannel 0\n'
RUN_LIMIT = 600


def main():
    ironc = str(Path(sys.argv[1]).resolve())
    keep = sys.argv[sys.argv.index('--keep') + 1] if '--keep' in sys.argv else None
    rounds = int(sys.argv[sys.argv.index('--rounds') + 1]) if '--rounds' in sys.argv else 100000
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(keep or tmp)
        work.mkdir(parents=True, exist_ok=True)
        src = work / 'closure_stores_itself.iron'
        src.write_text(PROGRAM)
        for name, flags, n in (('plain', None, rounds * 10),
                               ('thread', '-fsanitize=thread -g -O1', rounds),
                               ('address', '-fsanitize=address -g -O1', rounds)):
            env = dict(os.environ)
            if flags:
                env['IRON_CFLAGS'] = flags
            # The pair may stay when both let go at once: no leak is asked for.
            env['ASAN_OPTIONS'] = 'detect_leaks=0'
            exe = work / ('closure_stores_itself_' + name)
            r = subprocess.run([ironc, 'build', '--borrow-check=off', str(src), '-o', str(exe)],
                               capture_output=True, text=True, env=env)
            if r.returncode:
                if flags and 'error[' not in r.stderr:
                    print('closure_stores_itself: no build with ' + flags)
                    continue
                print('FAIL %s: does not build\n%s' % (name, r.stderr[:2000]))
                failed += 1
                continue
            try:
                r = subprocess.run([str(exe), str(n)], capture_output=True, text=True,
                                   env=env, timeout=RUN_LIMIT)
            except subprocess.TimeoutExpired:
                print('FAIL %s: still running after %d s' % (name, RUN_LIMIT))
                failed += 1
                continue
            if r.returncode or r.stdout != EXPECTED or 'Sanitizer' in r.stderr:
                if flags and 'unexpected memory mapping' in r.stderr:
                    print('closure_stores_itself: no run with ' + flags)
                    continue
                print('FAIL %s: exit %d, %s\n%s' % (name, r.returncode, r.stdout[-200:], r.stderr[:3000]))
                failed += 1
    print('closure_stores_itself: %d failed' % failed)
    return 1 if failed else 0


sys.exit(main())
