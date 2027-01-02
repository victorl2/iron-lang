#!/usr/bin/env python3
"""A lock around values that have locks of their own (#4340).

`Depot` keeps a list of `shared Shard` in a lock, and each shard keeps a
`shared Cell` in another. A cell is ordered by the lock of its shard; the lock
around the list holds no cell. Every way a task and the code beside it may
come to one cell is written with a `Mutex` and an `RWLock` in both places:

  fine   each cell is in the lock of one shard: accepted;
  race   a cell is in two shards, or has a name outside its lock: E0379.

    lock_in_lock_matrix.py IRONC [--jobs N] [--tsan]

--tsan builds each program with the checker off and runs it under
ThreadSanitizer, up to twelve times for a race, which a run may miss.
"""
import argparse
import itertools
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

CELL='object Cell {\n    var v: Int\n    init() { self.v = 0 }\n}\n'
def prog(lock,outer,shard_init,extra_shard,set_extra,make,sides,pre=''):
    w={'Mutex':'lock','RWLock':'write'}
    return CELL+f'''object Shard {{
    val m: {lock}[shared Cell]
    {shard_init}
    func hit() {{
        val g = self.m.{w[lock]}()
        val c = g.get()
        c.v += 1
    }}
{extra_shard}}}
object Depot {{
    val all: {outer}[[shared Shard]]
    init() {{
        var none: [shared Shard] = []
        self.all = {outer}(none.take())
    }}
    func add(s: shared Shard) {{
        val g = self.all.{w[outer]}()
        var a = g.get()
        a.push(s)
        g.set(a.take())
    }}
    func at(i: Int) -> shared Shard {{
        val g = self.all.{w[outer]}()
        return g.get()[i]
    }}
{set_extra}}}
{pre}func main() {{
    val s = shared Depot()
{make}
    val t = spawn("t") {{
        {sides[0]}
        return 1
    }}
    {sides[1]}
    println("{{await t}}")
}}
'''
OWN='init() { self.m = @(shared Cell()) }'; GIVEN='init(c: shared Cell) { self.m = @(c) }'
GIVE='    func give() -> shared Cell {\n        val g = self.m.$()\n        return g.get()\n    }\n'
PUTIN='    func put(c: shared Cell) {\n        val g = self.m.$()\n        g.set(c)\n    }\n'
HIT='func work(s: shared Depot, i: Int) { for k in range(4000) { s.at(i).hit() } }\n'
RAW='func raw(c: shared Cell) { for k in range(4000) { c.v += 1 } }\n'
two='    s.add(shared Shard())\n    s.add(shared Shard())'
C={}
for lock,outer in itertools.product(('Mutex','RWLock'),repeat=2):
    w={'Mutex':'lock','RWLock':'write'}[lock]
    f=lambda x:x.replace('@',lock).replace('$',w)
    k=f'{lock}-{outer}-'
    def add(n,bad,init,se,ste,make,sides): C[k+n]=(bad,prog(lock,outer,f(init),f(se),f(ste),make,sides,HIT+RAW))
    add('own_same',0,OWN,'','',two,('work(s, 0)','work(s, 0)'))
    add('own_other',0,OWN,'','',two,('work(s, 0)','work(s, 1)'))
    add('given_new',0,GIVEN,'','','    s.add(shared Shard(shared Cell()))\n    s.add(shared Shard(shared Cell()))',('work(s, 0)','work(s, 1)'))
    add('one_cell_two_shards',1,GIVEN,'','','    val c = shared Cell()\n    s.add(shared Shard(c))\n    s.add(shared Shard(c))',('work(s, 0)','work(s, 1)'))
    add('named_outside',1,GIVEN,'','','    val c = shared Cell()\n    s.add(shared Shard(c))',('work(s, 0)','raw(c)'))
    add('put_in_second',1,OWN,PUTIN,'',two+'\n    val c = shared Cell()\n    s.at(0).put(c)\n    s.at(1).put(c)',('work(s, 0)','work(s, 1)'))
    add('put_and_raw',1,OWN,PUTIN,'',two+'\n    val c = shared Cell()\n    s.at(0).put(c)',('work(s, 0)','raw(c)'))
    add('given_out',1,OWN,GIVE,'',two,('work(s, 0)','raw(s.at(0).give())'))
    add('given_out_twice',1,OWN,GIVE+PUTIN,'',two+'\n    s.at(1).put(s.at(0).give())',('work(s, 0)','work(s, 1)'))
    add('same_shard_twice',0,OWN,'','','    val x = shared Shard()\n    s.add(x)\n    s.add(x)',('work(s, 0)','work(s, 1)'))
    add('shard_named_outside',0,OWN,'','','    val x = shared Shard()\n    s.add(x)',('work(s, 0)','for k in range(4000) { x.hit() }'))
    add('list_cell',1,GIVEN,'','','    val cs = [shared Cell()]\n    for i in range(2) { s.add(shared Shard(cs[0])) }',('work(s, 0)','work(s, 1)'))
    add('global_cell',1,GIVEN,'','','    s.add(shared Shard(gc))',('work(s, 0)','raw(gc)'))
    C[k+'global_cell']=(1,C[k+'global_cell'][1].replace('func main','val gc = shared Cell()\nfunc main'))

# A shard with two locks: one cell in both where the shard is made, which
# the code that uses it does not show, and a cell for each.
TWO = CELL + """object Half {
    val m: @[shared Cell]
    init(c: shared Cell) { self.m = @(c) }
    func hit() {
        val g = self.m.$()
        g.get().v += 1
    }
}
object Shard {
    val a: shared Half
    val b: shared Half
    BODY
    func hit() { self.a.hit() }
    func hat() { self.b.hit() }
}
object Depot {
    val all: Mutex[[shared Shard]]
    init() {
        var none: [shared Shard] = []
        self.all = Mutex(none.take())
    }
    func add(s: shared Shard) {
        val g = self.all.lock()
        var a = g.get()
        a.push(s)
        g.set(a.take())
    }
    func at(i: Int) -> shared Shard {
        val g = self.all.lock()
        return g.get()[i]
    }
}
MAKE
func main() {
    val s = shared Depot()
    s.add(NEW)
    val t = spawn("t") {
        for k in range(4000) { s.at(0).hit() }
        return 1
    }
    for k in range(4000) { s.at(0).hat() }
    println("{await t}")
}
"""
KINDS = {
    'init': ("""init() {
        val k = shared Cell()
        self.a = shared Half(k)
        self.b = shared Half(OTHER)
    }""", '', 'shared Shard()'),
    'function': ('', 'func make() -> shared Shard {\n    val k = shared Cell()\n    return shared Shard(shared Half(k), shared Half(OTHER))\n}', 'make()'),
    'set': ("""init() {
        self.a = shared Half(shared Cell())
        self.b = shared Half(shared Cell())
        val g = self.a.m.$()
        val h = self.b.m.$()
        val k = shared Cell()
        g.set(k)
        h.set(OTHER)
    }""", '', 'shared Shard()'),
}
for lock, take in (('Mutex', 'lock'), ('RWLock', 'write')):
    for kind, (body, make, new) in KINDS.items():
        for bad, other in ((1, 'k'), (0, 'shared Cell()')):
            text = TWO.replace('BODY', body).replace('MAKE', make).replace('NEW', new).replace('OTHER', other)
            C[f'{lock}-made_by_{kind}-{"one" if bad else "each"}'] = (bad, text.replace('@', lock).replace('$', take))


def sanitized(ironc, path, bad):
    exe = path[:-5] + ('.exe' if os.name == 'nt' else '.bin')
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                       env=dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O1'))
    if b.returncode:
        return 'does not build: ' + (b.stdout + b.stderr)[-300:]
    for _ in range(12 if bad else 3):
        r = subprocess.run([exe], capture_output=True, text=True, timeout=300)
        if 'data race' in r.stderr:
            return None if bad else 'ThreadSanitizer reports a race'
        if r.returncode or not r.stdout.endswith('1\n'):
            return 'exit %d: %s' % (r.returncode, r.stderr[:300])
    return 'no race in 12 runs' if bad else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--tsan', action='store_true')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)

    def one(name):
        bad, text = C[name]
        path = os.path.join(work, name + '.iron')
        with open(path, 'w') as f:
            f.write(text)
        if a.tsan:
            return name, sanitized(ironc, path, bad)
        for mode in ('on', 'strict'):
            r = subprocess.run([ironc, 'check', '--borrow-check=' + mode, path], capture_output=True, text=True)
            codes = sorted(set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr)))
            if codes != (['E0379'] if bad else []) or (r.returncode != 0) != bool(bad):
                return name, '%s: exit %d %s' % (mode, r.returncode, codes)
        return name, None

    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(a.jobs) as pool:
        wrong = [(n, why) for n, why in pool.map(one, C) if why]
    for n, why in wrong:
        print('FAIL %s: %s' % (n, why))
    if wrong or len(C) != 64:
        return 1
    print('lock_in_lock_matrix OK: %d programs, %d of them races' % (len(C), sum(bad for bad, _ in C.values())))
    return 0


if __name__ == '__main__':
    sys.exit(main())
