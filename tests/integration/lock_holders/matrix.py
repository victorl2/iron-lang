#!/usr/bin/env python3
"""A lock, a channel or an arena held directly by a value is destroyed once,
with that value (#1871, #2990).

A `Mutex`, an `RWLock`, a `Channel` or an `Arena` in the field of an object
was destroyed with the object; one held by an optional, an array of fixed
size, a bounded vector, a tuple, an enum payload, a map value or a `heap`
binding never was. This writes one program for every combination of

  the kind     Mutex, RWLock, Channel, Arena
  the holder   what holds it directly, alone and inside something else
  the use      what the program does with the holder: lets it end, replaces
               it, lends it, returns it, takes it apart, captures it, ...

builds it with --borrow-check=off (with --checked: on) and runs it under
valgrind. What a lock guards (what waits in a channel) is a `shared` object
whose `drop` block prints, so each lock that is destroyed says so: every one
that was made ends exactly once, no memory is lost, and none is used after
it was freed.

Usage: matrix.py IRONC WORKDIR [--shard K/N] [--stride N] [--only TEXT]
                 [-j N] [--no-valgrind] [--keep] [--checked]
                 [--print-outcomes]
"""
import os
import re
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object D {
    val id: Int
    init(i: Int) { self.id = i
        println("made {i}") }
    drop { println("drop {self.id}") }
}
'''

# kind -> (type, `mk` and `look`: how one is made and what is read of it)
KINDS = {
    'mutex': ('Mutex[shared D]', '''func mk(i: Int) -> Mutex[shared D] { return Mutex(shared D(i)) }
func look(m: Mutex[shared D]) -> Int { return m.lock().get().id }
'''),
    'rwlock': ('RWLock[shared D]', '''func mk(i: Int) -> RWLock[shared D] { return RWLock(shared D(i)) }
func look(m: RWLock[shared D]) -> Int { return m.read().get().id }
'''),
    # (a channel is made empty, since a local one is not returned; `look`
    # leaves an object waiting in it, which ends with the channel)
    'channel': ('Channel[shared D]', '''func mk(i: Int) -> Channel[shared D] { return Channel[shared D](9) }
func look(m: Channel[shared D]) -> Int {
    m.send(shared D(90))
    m.send(shared D(91))
    val d = m.recv()
    return 1
}
'''),
    'arena': ('Arena', '''func mk(i: Int) -> Arena { return Arena(64 * i) }
func look(m: Arena) -> Int { return 1 }
'''),
}

# holder -> (declarations, its type, a new one that holds the locks i and
# i + 1 or only i, the body of `see(h: H) -> Int`)
HOLDERS = {
    'optional': ('', '@T?', 'mk(%d)', 'if h != null { return look(h) }\n    return 0'),
    'fixed': ('', '[@T; 2]', '[mk(%d), mk(%d)]', 'return look(h[0]) + look(h[1])'),
    'bounded': ('', '[@T; <=3]', '[mk(%d), mk(%d)]', 'return look(h[0]) + look(h[h.len() - 1])'),
    'tuple': ('', '(@T, String)', '(mk(%d), "a")', 'return 1'),
    'payload': ('enum Latch { Open, Held(@T) }\n', 'Latch', 'Latch.Held(mk(%d))',
                'match h {\n        Latch.Held(m) -> return look(m)\n        Latch.Open -> return 0\n    }'),
    'payloads': ('enum Pair { None, Two(@T, Int, @T) }\n', 'Pair', 'Pair.Two(mk(%d), 5, mk(%d))',
                 'match h {\n        Pair.Two(a, n, b) -> return look(a) + n + look(b)\n        Pair.None -> return 0\n    }'),
    'generic': ('enum Opt[T] { Nothing, Just(T) }\n', 'Opt[@T]', 'Opt.Just(mk(%d))',
                'match h {\n        Opt.Just(m) -> return look(m)\n        Opt.Nothing -> return 0\n    }'),
    'object': ('object H { var a: @T?\n    var p: (@T, Int)\n    init(i: Int) { self.a = mk(i)\n'
               '        self.p = (mk(i + 1), 7) } }\n', 'H', 'H(%d)',
               'if h.a != null { return look(h.a) }\n    return 0', 2),
    'optional_payload': ('enum Slot { Free, Used(@T?) }\n', 'Slot', 'Slot.Used(mk(%d))',
                         'match h {\n        Slot.Used(m) -> { if m != null { return look(m) } }\n        Slot.Free -> return 0\n    }\n    return 1'),
    'payload_optional': ('enum Latch { Open, Held(@T) }\n', 'Latch?', 'Latch.Held(mk(%d))',
                         'if h != null {\n        match h {\n            Latch.Held(m) -> return look(m)\n            Latch.Open -> return 0\n        }\n    }\n    return 1'),
    'fixed_optional': ('', '[@T?; 2]', '[mk(%d), mk(%d)]', 'if h[0] != null { return h.len() }\n    return 0'),
    'tuple_fixed': ('', '([@T; 2], Int)', '([mk(%d), mk(%d)], 3)', 'return 1'),
    'list': ('enum Latch { Open, Held(@T) }\n', '[Latch]', '[Latch.Held(mk(%d)), Latch.Open, Latch.Held(mk(%d))]',
             'var n = 0\n    for l in h {\n        match l {\n            Latch.Held(m) -> { n += look(m) }\n            Latch.Open -> { n += 1 }\n        }\n    }\n    return n'),
    'map': ('func table(i: Int) -> Map[Int, @T] {\n    var t: Map[Int, @T] = Map()\n    t.put(1, mk(i))\n'
            '    t.put(2, mk(i + 1))\n    return t\n}\n', 'Map[Int, @T]', 'table(%d)',
            'return look(h.get(1)) + look(h.get(2))', 2),
}


def make(holder, i):
    """A new holder of the locks from i on, and how many it holds."""
    new = HOLDERS[holder][2]
    n = HOLDERS[holder][4] if len(HOLDERS[holder]) > 4 else new.count('%d')
    return new % tuple(i + k for k in range(new.count('%d')))


# use -> the program after the declarations; `@N1`, `@N2` make a holder,
# `@H` is its type.
USES = {
    'end': 'func main() {\n    val h: @H = @N1\n    println("saw {see(h)}")\n}\n',
    'unused': 'func main() {\n    val h: @H = @N1\n    println("made")\n}\n',
    'block': '''func main() {
    for i in range(2) {
        val h: @H = @N1
        if i == 1 { println("skip")
            continue }
        println("saw {see(h)}")
    }
}
''',
    'replace': '''func main() {
    var h: @H = @N1
    println("saw {see(h)}")
    h = @N2
    println("saw {see(h)}")
}
''',
    'make': '''func give(a: Bool) -> @H {
    val h: @H = @N1
    if a { return h }
    println("other")
    return @N2
}
func main() {
    val h = give(true)
    println("saw {see(h)}")
    println("saw {see(give(false))}")
}
''',
    'global': '''var g: @H = @N1
func main() {
    println("saw {see(g)}")
    g = @N2
    println("saw {see(g)}")
}
''',
    'field': '''object Keep { var h: @H
    var n: Int
    init() { self.h = @N1
        self.n = 1 } }
func main() {
    var k = Keep()
    println("saw {see(k.h)}")
    k.h = @N2
    println("saw {see(k.h)}")
}
''',
    'shared': '''object Keep { var h: @H
    init() { self.h = @N1 } }
func main() {
    val k = shared Keep()
    val l = k
    println("saw {see(l.h)}")
    l.h = @N2
    println("saw {see(k.h)}")
}
''',
    'take': '''func eat(h: @H) -> Int { return see(h) }
func main() {
    var h: @H = @N1
    val o = h.take()
    println("saw {eat(o)}")
    h = @N2
    println("saw {eat(h)}")
}
''',
    'var_param': '''func change(var h: @H) { h = @N2 }
func main() {
    var h: @H = @N1
    change(h)
    println("saw {see(h)}")
}
''',
    'lambda': '''func main() {
    val h: @H = @N1
    val f = func() -> Int { return see(h) }
    println("saw {f()} {f()}")
}
''',
    'lambda_kept': '''func later() -> func() -> Int {
    val h: @H = @N1
    return func() -> Int { return see(h) }
}
func main() {
    val f = later()
    println("saw {f()} {f()}")
}
''',
    'lambda_var': '''func main() {
    var h: @H = @N1
    val f = func() { println("saw {see(h)}") }
    f()
    h = @N2
    f()
}
''',
    'spawn': '''func main() {
    val h: @H = @N1
    val t = spawn("t") { println("saw {see(h)}") }
    await t
    println("saw {see(h)}")
}
''',
    'defer': '''func main() {
    val h: @H = @N1
    defer println("last {see(h)}")
    println("saw {see(h)}")
}
''',
    'heap_object': '''object Keep { var h: @H
    init() { self.h = @N1 } }
func main() {
    val k = heap Keep()
    println("saw {see(k.h)}")
    free k
}
''',
}

# Uses that only one holder has: name -> (holder, program).
SINGLE = {
    'plain_heap': ('optional', 'func main() {\n    val h = heap mk(1)\n    println("made")\n    free h\n}\n'),
    'to_null': ('optional', 'func main() {\n    var h: @T? = mk(1)\n    println("saw {see(h)}")\n    h = null\n'
                '    println("saw {see(h)}")\n    h = mk(2)\n    println("saw {see(h)}")\n}\n'),
    'from_null': ('optional', 'func main() {\n    var h: @T? = null\n    for i in range(3) { h = mk(i + 1) }\n'
                  '    println("saw {see(h)}")\n}\n'),
    'narrowed': ('optional', 'func main() {\n    val h: @T? = mk(1)\n    if h == null { return }\n'
                 '    println("saw {look(h)}")\n    val f = func() -> Int { return look(h) }\n    println("saw {f()}")\n}\n'),
    'return_param': ('optional', 'func same(h: @T?) -> @T? { return h }\nfunc main() {\n    val h: @T? = mk(1)\n'
                     '    val o = same(h)\n    println("saw {see(h)} {see(o)}")\n}\n'),
    'return_captured': ('optional', 'func main() {\n    val h: @T? = mk(1)\n    val f = func() -> @T? { return h }\n'
                        '    val o = f()\n    println("saw {see(h)} {see(o)}")\n}\n'),
    'return_cell': ('optional', 'func pick() -> @T? {\n    var h: @T? = null\n    val f = func() { h = mk(1) }\n    f()\n'
                    '    return h\n}\nfunc main() {\n    val o = pick()\n    println("saw {see(o)}")\n}\n'),
    'return_deferred': ('optional', 'func pick() -> @T? {\n    var h: @T? = mk(1)\n    defer { h = mk(2) }\n    return h\n}\n'
                        'func main() {\n    val o = pick()\n    println("saw {see(o)}")\n}\n'),
    'destructure': ('tuple', 'func main() {\n    val (m, s) = (mk(1), "b")\n    println("saw {look(m)} {s}")\n}\n'),
    'destructure_call': ('tuple', 'func give() -> (@T, String) { return (mk(1), "b") }\nfunc main() {\n'
                         '    val (m, s) = give()\n    println("saw {look(m)} {s}")\n}\n'),
    'destructure_field': ('tuple', 'object Keep { var t: (@T, String)\n    init() { self.t = (mk(1), "b") } }\n'
                          'func give() -> Keep { return Keep() }\nfunc main() {\n    val (m, s) = give().t\n'
                          '    println("saw {look(m)} {s}")\n}\n'),
    'set_element': ('fixed', 'func main() {\n    var h: [@T; 2] = [mk(1), mk(2)]\n    h[1] = mk(3)\n    println("saw {see(h)}")\n}\n'),
    'loop': ('fixed', 'func main() {\n    val h: [@T; 2] = [mk(1), mk(2)]\n    var n = 0\n    for m in h { n += look(m) }\n'
             '    println("saw {n}")\n}\n'),
    'clear': ('bounded', 'func main() {\n    var h: [@T; <=3] = []\n    for r in range(3) {\n        h.push(mk(2 * r + 1))\n'
              '        h.push(mk(2 * r + 2))\n        h.clear()\n    }\n    println("saw {h.len()}")\n}\n'),
    'pop': ('bounded', 'func main() {\n    var h: [@T; <=3] = [mk(1), mk(2), mk(3)]\n    val a = h.pop()\n'
            '    println("saw {h.len()}")\n    h.remove(0)\n    println("saw {h.len()}")\n    h.push(mk(4))\n'
            '    h[0] = mk(5)\n    println("saw {see(h)}")\n}\n'),
    'overwrite': ('map', 'func main() {\n    var t = table(1)\n    t.put(1, mk(3))\n    println("saw {see(t)}")\n'
                  '    t.remove(2)\n    println("saw {t.len()}")\n    t.clear()\n    println("saw {t.len()}")\n    t.put(1, mk(4))\n}\n'),
    'find': ('map', 'func main() {\n    val t = table(1)\n    val a = t.find(1)\n    val b = t.find(9)\n'
             '    if a != null { println("saw {look(a)}") }\n    println("none {b == null} {see(t)}")\n}\n'),
    'map_loop': ('map', 'func main() {\n    val t = table(1)\n    var n = 0\n    for k in t.keys() { n += look(t.get(k)) }\n'
                 '    println("saw {n}")\n}\n'),
    'map_optional': ('map', 'func main() {\n    var t: Map[Int, @T?] = Map()\n    t.put(1, mk(1))\n    t.put(2, null)\n'
                     '    t.put(1, mk(2))\n    println("saw {t.len()}")\n}\n'),
    'map_payload': ('payload', 'func main() {\n    var t: Map[String, Latch] = Map()\n    t.put("a", Latch.Held(mk(1)))\n'
                    '    t.put("a", Latch.Held(mk(2)))\n    println("saw {see(t.get("a"))}")\n}\n'),
    'result': ('optional', 'func open(ok: Bool) -> Result[@T, String] {\n    if ok { return Result.Ok(mk(1)) }\n'
               '    return Result.Err("no")\n}\nfunc more() -> Result[Int, String] {\n    val m = try open(true)\n'
               '    println("saw {look(m)}")\n    val n = try open(false)\n    return Result.Ok(look(n))\n}\nfunc main() {\n'
               '    match open(true) {\n        Result.Ok(m) -> println("saw {look(m)}")\n        Result.Err(e) -> println(e)\n    }\n'
               '    val m = open(true).expect("lock")\n    println("saw {look(m)}")\n'
               '    match more() {\n        Result.Ok(n) -> println("saw {n}")\n        Result.Err(e) -> println(e)\n    }\n}\n'),
    'match_take': ('payload', 'func main() {\n    val m = match Latch.Held(mk(1)) {\n        Latch.Held(x) -> x\n'
                   '        Latch.Open -> mk(2)\n    }\n    println("saw {look(m)}")\n}\n'),
    'temporary': ('payload', 'func give() -> Latch { return Latch.Held(mk(1)) }\nfunc main() {\n    give()\n'
                  '    println("saw {see(give())}")\n    val t = (give(), 1)\n    println("end")\n}\n'),
    'task': ('optional', 'func give() -> @T? { return mk(1) }\nfunc main() {\n    val t = spawn("t") { return give() }\n'
             '    val h = await t\n    println("saw {see(h)}")\n}\n'),
    'in_channel': ('optional', 'func main() {\n    val c = Channel[@T?](2)\n    c.send(mk(1))\n    c.send(mk(2))\n'
                   '    val h = c.recv()\n    println("saw {see(h)}")\n}\n'),
    'in_mutex': ('payload', 'func main() {\n    val c = Mutex(Latch.Held(mk(1)))\n    var g = c.lock()\n'
                 '    g.set(Latch.Held(mk(2)))\n    println("set")\n}\n'),
    'boxed': ('payload', 'enum Chain { Stop, Link(@T, Chain) }\nfunc main() {\n'
              '    val c = Chain.Link(mk(1), Chain.Link(mk(2), Chain.Stop))\n    println("made")\n}\n'),
}


def programs():
    out = []
    for kname, (t, fns) in KINDS.items():
        def emit(name, holder, body):
            decl, ht, _, see = HOLDERS[holder][:4]
            src = (HEAD + fns + decl + 'func see(h: @H) -> Int {\n    ' + see + '\n}\n' + body)
            src = (src.replace('@N1', make(holder, 1)).replace('@N2', make(holder, 11))
                   .replace('@H', ht).replace('@T', t))
            out.append(('%s-%s' % (kname, name), src))
        for hname in HOLDERS:
            for uname, body in USES.items():
                emit('%s-%s' % (hname, uname), hname, body)
        for sname, (hname, body) in SINGLE.items():
            emit(sname, hname, body)
    return out


def run_one(ironc, work, name, src, valgrind, keep, mode):
    base = os.path.join(work, name + ('.on' if mode else ''))
    path = base + '.iron'
    with open(path, 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', path, '-o', base + '.bin'] + mode, capture_output=True, text=True,
                       timeout=600, stdin=subprocess.DEVNULL)
    if b.returncode != 0:
        codes = re.findall(r'error\[?(E\d+)', b.stdout + b.stderr)
        return name, 'rejected ' + codes[0] if codes else 'build failed', (b.stdout + b.stderr)[:1500]
    cmd = [base + '.bin']
    if valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
               '--errors-for-leak-kinds=definite,indirect', '--show-leak-kinds=definite,indirect'] + cmd
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=600, stdin=subprocess.DEVNULL)
    if not keep:
        for p in (path, base + '.bin'):
            os.unlink(p)
    made = Counter(re.findall(r'^made (\d+)$', r.stdout, re.M))
    drop = Counter(re.findall(r'^drop (\d+)$', r.stdout, re.M))
    detail = r.stdout + r.stderr[:3000]
    if r.returncode == 99:
        kind = 'lost' if 'Invalid' not in r.stderr and 'uninitialised' not in r.stderr else 'memory error'
        return name, kind, detail
    if r.returncode != 0:
        return name, 'exit %d' % r.returncode, detail
    if made != drop:
        return name, 'made %s dropped %s' % (dict(made - drop), dict(drop - made)), detail
    return name, 'ok', detail


def load_outcomes():
    """The programs that do not build, with the code of the error. (Every
    other one builds, runs and ends each lock once.)"""
    out = {}
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'outcomes.txt')) as f:
        for line in f:
            line = line.split('#')[0].split()
            if line:
                out[line[0]] = 'rejected ' + line[1]
    return out


def main():
    flags = {'--shard': '0/1', '--stride': '1', '--only': '', '-j': '1'}
    on, pos, args = set(), [], sys.argv[1:]
    while args:
        a = args.pop(0)
        if a in flags:
            flags[a] = args.pop(0)
        elif a.startswith('-'):
            on.add(a)
        else:
            pos.append(a)
    ironc, work = pos
    os.makedirs(work, exist_ok=True)
    valgrind = '--no-valgrind' not in on
    if valgrind and subprocess.run(['which', 'valgrind'], capture_output=True).returncode != 0:
        print('lock_holders SKIPPED: no valgrind')
        return 0
    k, n = map(int, flags['--shard'].split('/'))
    progs = [p for p in programs() if flags['--only'] in p[0]][::int(flags['--stride'])][k::n]
    mode = ['--borrow-check=on'] if '--checked' in on else ['--borrow-check=off']
    with ThreadPoolExecutor(int(flags['-j'])) as ex:
        results = list(ex.map(lambda p: run_one(ironc, work, p[0], p[1], valgrind, '--keep' in on, mode), progs))
    if '--print-outcomes' in on:
        for name, outcome, detail in results:
            print('%s %s' % (name, outcome))
        return 0
    expected = load_outcomes()
    failures = 0
    for name, outcome, detail in results:
        if outcome != expected.get(name, 'ok') and not (
                '--checked' in on and outcome.startswith('rejected')):
            failures += 1
            print('FAIL %s: %s, expected %s\n%s' % (name, outcome, expected.get(name, 'ok'), detail))
    print('lock_holders: %d programs, %s' % (
        len(results), ', '.join('%d %s' % (v, c) for c, v in sorted(Counter(r[1] for r in results).items()))))
    if failures:
        print('lock_holders FAILED (%d)' % failures)
        return 1
    print('lock_holders OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
