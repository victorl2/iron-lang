#!/usr/bin/env python3
"""A value of a random type read under a write that an atomic orders (#3098).

    lent_ordered_fuzz.py run  IRONC OUTDIR FIRST COUNT [-jN] [--valgrind]
    lent_ordered_fuzz.py show SEED

A program here has one type, made of objects, lists (also in columns), maps,
sets, boxes, arrays, optionals, enums, recursive enums, interface values,
handles, function values and locks in one another, and three functions for
every type in it: `mk` makes a value of a number, `rd` writes all of it as a
text, `wr` changes all of it. The value is kept in a global, in a list, a map,
a shared object and two arrays, and is given to a call in each of the WAYS.
(Not as the variable of a loop over an array: the loop pins the lists of the
whole array, and a write that moves one stops the program, manual 6.9.)
Under the call a task changes every one of them and sets an atomic; the call
waits for the atomic and only then reads. It must read what `mk` made, and
the program must run to its end.

Built with --borrow-check=off: the checker refuses these programs.
"""
import os
import random
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


class Gen:
    def __init__(s,seed):
        s.r=random.Random(seed); s.d=[]; s.f=[]; s.n=0; s.memo={}; s.impl=[]
    def new(s,p): s.n+=1; return p+str(s.n)
    def ty(s,d):
        k=s.r.choice(['Int','String']) if d<=0 else s.r.choice(['Int','String','list','list','map','set','box','obj','obj','enum','if','opt','arr','bv','soa','rc','func','rec','mutex'])
        if k in('Int','String'): return s.reg(k,k)
        if k=='list':
            e=s.ty(d-1); return s.reg('[%s]'%e,'list',e)
        if k=='soa':
            e=s.obj(d-1); return s.reg('[%s, layout: soa]'%e,'list',e)
        if k=='arr': e=s.obj(d-1); return s.reg('[%s; 2]'%e,'arr',e)
        if k=='bv': e=s.obj(d-1); return s.reg('[%s; <=3]'%e,'arr',e)
        if k=='map': e=s.ty(d-1); return s.reg('Map[Int, %s]'%e,'map',e)
        if k=='set': return s.reg('Set[Int]','set')
        if k=='box': e=s.obj(d-1); return s.reg('Box[%s]'%e,'box',e)
        if k=='rc': e=s.obj(d-1,frozen=True); return s.reg('shared %s'%e,'rc',e)
        if k=='opt':
            e=s.obj(d-1); return s.reg('%s?'%e,'opt',e)
        if k=='func': return s.reg('func() -> Int','func')
        if k=='mutex': return s.reg('Mutex[Int]','mutex')
        if k=='enum': 
            a,b=s.ty(d-1),s.ty(d-1); n=s.new('En'); s.d.append('enum %s { Aa(%s, Int), Bb(%s), Cc }'%(n,a,b)); return s.reg(n,'enum',a,b)
        if k=='rec':
            a=s.ty(d-1); n=s.new('Re'); s.d.append('enum %s { Lf(%s), Nd(%s, Int) }'%(n,a,n)); return s.reg(n,'rec',a)
        if k=='if':
            n=s.new('If'); s.d.append('interface %s {\n    readonly func txt%s() -> String\n    func put%s()\n}'%(n,n,n))
            a=s.obj(d-1,n); b=s.obj(d-1,n,large=True); return s.reg(n,'if',a,b)
        return s.obj(d-1)
    def reg(s,t,k,*e):
        s.memo[t]=(k,e); return t
    def fn(s,t): return ''.join(c if c.isalnum() else '_%d_'%ord(c) for c in t)
    def obj(s,d,iface=None,large=False,frozen=False):
        fs=[s.ty(d) for _ in range(s.r.randint(1,3))]
        n=s.new('Ob')
        pads=9 if large else 0
        t='object %s%s {\n'%(n,' impl '+iface if iface else '')
        t+=''.join('    var f%d: %s\n'%(i,f) for i,f in enumerate(fs))+''.join('    var p%d: Int\n'%i for i in range(pads))
        t+='    init(n: Int) {\n'+''.join('        self.f%d = mk%s(n + %d)\n'%(i,s.fn(f),i) for i,f in enumerate(fs))+''.join('        self.p%d = n\n'%i for i in range(pads))+'    }\n'
        if iface:
            t+='    readonly func txt%s() -> String { return rd%s(self) }\n    func put%s() { wr%s(self) }\n'%(iface,n,iface,n)
        t+='}'
        s.d.append(t); s.reg(n,'obj',*fs)
        s.memo[n]=('obj',tuple(fs)); s.pads=getattr(s,'pads',{}); s.pads[n]=pads
        return n
    def funcs(s):
        o=[]
        for t,(k,e) in s.memo.items():
            q=s.fn(t); M='func mk%s(n: Int) -> %s {\n'%(q,t); R='func rd%s(v: %s) -> String {\n'%(q,t); W='func wr%s(var v: %s) {\n'%(q,t)
            E=[s.fn(x) for x in e]
            if k=='Int': M+='    return n\n';R+='    return "{v}"\n';W+='    v = 700\n'
            elif k=='String': M+='    return "text number {n} is long enough for the heap"\n';R+='    return v\n';W+='    v = "another text {v.len()} which is long as well and new"\n'
            elif k=='list':
                M+='    var r: %s = []\n    r.push(mk%s(n))\n    r.push(mk%s(n + 1))\n    return r.take()\n'%(t,E[0],E[0])
                R+='    var s = "["\n    for i in range(v.len()) { s = s + rd%s(v[i]) + "," }\n    return s + "]"\n'%E[0]
                W+='    wr%s(v[0])\n    v[1] = mk%s(80)\n    v.push(mk%s(90))\n'%(E[0],E[0],E[0])
                if s.r.random()<.4: W+='    v.pop()\n    v.pop()\n'
            elif k=='arr':
                M+='    return [mk%s(n), mk%s(n + 1)]\n'%(E[0],E[0])
                R+='    return rd%s(v[0]) + "/" + rd%s(v[1])\n'%(E[0],E[0])
                W+='    wr%s(v[0])\n    v[1] = mk%s(80)\n'%(E[0],E[0])
            elif k=='map':
                M+='    var r = %s()\n    r.put(0, mk%s(n))\n    r.put(1, mk%s(n))\n    return r.take()\n'%(t,E[0],E[0])
                R+='    return "{v.len()}" + rd%s(v.get(0)) + rd%s(v.get(1))\n'%(E[0],E[0])
                W+='    v.put(0, mk%s(70))\n    v.remove(1)\n    for i in range(20) { v.put(i + 1, mk%s(71)) }\n'%(E[0],E[0])
            elif k=='set':
                M+='    var r = Set[Int]()\n    r.add(n)\n    return r.take()\n';R+='    return "{v.len()}{v.has(1)}"\n';W+='    for i in range(20) { v.add(i) }\n'
            elif k=='box':
                M+='    return Box[%s](mk%s(n))\n'%(e[0],E[0]);R+='    return v.unwrap().tx()\n';W+='    v.unwrap().wx()\n    v = Box[%s](mk%s(70))\n'%(e[0],E[0])
            elif k=='rc':
                M+='    return shared %s(n)\n'%e[0];R+='    return v.tx()\n';W+='    v = shared %s(70)\n'%e[0]
            elif k=='opt':
                M+='    return mk%s(n)\n'%E[0];R+='    if v != null { return v.tx() }\n    return "null"\n';W+='    v = mk%s(70)\n'%E[0]
            elif k=='func': M+='    val c = "captured {n} long enough for the heap"\n    return func() -> Int { return n + c.len() }\n';R+='    return "{v()}"\n';W+='    v = func() -> Int { return 70 }\n'
            elif k=='mutex': M+='    return Mutex[Int](n)\n';R+='    return "{v.lock().get()}"\n';W+='    v = Mutex[Int](70)\n'
            elif k=='enum':
                M+='    if n %% 3 == 2 { return %s.Bb(mk%s(n)) }\n    return %s.Aa(mk%s(n), n)\n'%(t,E[1],t,E[0])
                R+='    match v {\n        %s.Aa(a, i) -> { return rd%s(a) + "{i}" }\n        %s.Bb(b) -> { return rd%s(b) }\n        %s.Cc -> { return "c" }\n    }\n'%(t,E[0],t,E[1],t)
                W+='    v = mk%s(70)\n'%q
            elif k=='rec':
                M+='    return %s.Nd(%s.Nd(%s.Lf(mk%s(n)), n), 1)\n'%(t,t,t,E[0])
                R+='    match v {\n        %s.Lf(a) -> { return rd%s(a) }\n        %s.Nd(x, i) -> { return rd%s(x) + "{i}" }\n    }\n'%(t,E[0],t,q)
                W+='    v = %s.Lf(mk%s(70))\n'%(t,E[0])
            elif k=='if':
                M+='    if n %% 2 == 0 { return %s(n) }\n    return %s(n)\n'%(e[0],e[1]);R+='    return v.txt%s()\n'%t;W+='    v.put%s()\n'%t
                if s.r.random()<.4: W+='    v = mk%s(71)\n'%q
            elif k=='obj':
                M+='    return %s(n)\n'%t
                R+='    return "("'+''.join(' + rd%s(v.f%d)'%(x,i) for i,x in enumerate(E))+' + ")"\n'
                W+=''.join('    wr%s(v.f%d)\n'%(x,i) for i,x in enumerate(E))
                o.append('patch object %s {\n    readonly func tx() -> String { return rd%s(self) }\n    func wx() { wr%s(self) }\n}'%(t,q,q))
            o.append(M+'}');o.append(R+'}');o.append(W+'}')
        return o


WAYS=['go(g)','go(gl[1])','two(g, late())','gc(g)','gcg(go, g)','go(gm.get(1))','loop()','go(ga[0])','go(gv[1])','go(gs.x)','gs.via()']


def prog(seed):
    g=Gen(seed); t=g.obj(3) if seed%3 else (g.memo and None or g.ty(3))
    k=g.memo[t][0]
    if k in('list','map','set','Int','String','func','rc','mutex'): t=g.obj(2)
    q=g.fn(t)
    S='import atomic\n'+'\n'.join(g.d)+'\n'+'\n'.join(g.funcs())+'''
object Hs {
    var x: @T
    init() { self.x = mk@Q(3) }
    func via() -> String { return go(self.x) }
}
val m = AtomicInt.new(0)
var g: @T = mk@Q(3)
var gl: [@T] = []
var gm = Map[Int, @T]()
var ga: [@T; 2] = [mk@Q(3), mk@Q(3)]
var gv: [@T; <=3] = [mk@Q(3), mk@Q(3)]
val gs = shared Hs()
func reset() {
    g = mk@Q(3)
    gl.clear()
    gl.push(mk@Q(1))
    gl.push(mk@Q(3))
    gm.put(1, mk@Q(3))
    gs.x = mk@Q(3)
    ga[0] = mk@Q(3)
    ga[1] = mk@Q(3)
    gv[0] = mk@Q(3)
    gv[1] = mk@Q(3)
}
func write() {
    wr@Q(g)
    wr@Q(gl[1])
    gm.put(1, mk@Q(70))
    wr@Q(gs.x)
    wr@Q(ga[0])
    wr@Q(ga[1])
    wr@Q(gv[0])
    wr@Q(gv[1])
}
func sync() {
    m.set(0)
    spawn("w") {
        write()
        m.set(1)
    }
    while m.get() == 0 {}
}
func go(v: @T) -> String {
    sync()
    return rd@Q(v)
}
func late() -> Int {
    sync()
    return 1
}
func two(v: @T, n: Int) -> String { return rd@Q(v) }
func gc(v: @T) -> String { return go(v) }
func gcg[X](f: func(X) -> String, v: X) -> String { return f(v) }
func loop() -> String {
    for i in range(1) { return go(gl[1]) }
    return ""
}
func say(n: Int, a: String) {
    val b = rd@Q(mk@Q(3))
    if a == b { println("ok") } else { println("way {n} BAD") }
}
func main() {
'''.replace('@T',t).replace('@Q',q)
    for i,w in enumerate(WAYS): S+='    reset()\n    say(%d, %s)\n'%(i,w)
    return S+'}\n'


def one(ironc, outdir, seed, valgrind):
    base = os.path.join(outdir, 'p%d' % seed)
    with open(base + '.iron', 'w', encoding='utf-8') as f:
        f.write(prog(seed))
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', base + '.iron', '-o', base + '.bin'],
                           capture_output=True, text=True, timeout=300)
        if b.returncode:
            return seed, 'does not build', (b.stderr + b.stdout)[:600]
        cmd = ['valgrind', '-q', '--fair-sched=yes', '--error-exitcode=77', '--leak-check=full',
               '--errors-for-leak-kinds=definite'] if valgrind else []
        r = subprocess.run(cmd + [base + '.bin'], capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return seed, 'timed out', ''
    if r.returncode or r.stdout != 'ok\n' * len(WAYS):
        return seed, 'exit %d' % r.returncode, r.stdout + r.stderr[:600]
    for end in ('.bin', '.bin.exe', '.iron'):   # (the program is a .exe on Windows)
        if os.path.exists(base + end):
            os.unlink(base + end)
    return seed, 'ok', ''


def main(argv):
    if len(argv) == 3 and argv[1] == 'show':
        print(prog(int(argv[2])))
        return 0
    if len(argv) < 6 or argv[1] != 'run':
        print(__doc__)
        return 2
    ironc, outdir, first, count = os.path.abspath(argv[2]), argv[3], int(argv[4]), int(argv[5])
    jobs = next((int(a[2:]) for a in argv if a.startswith('-j')), 1)
    os.makedirs(outdir, exist_ok=True)
    good = 0
    with ThreadPoolExecutor(jobs) as ex:
        for seed, status, text in ex.map(lambda s: one(ironc, outdir, s, '--valgrind' in argv),
                                         range(first, first + count)):
            good += status == 'ok'
            if status != 'ok':
                print('FAIL seed %d: %s\n%s' % (seed, status, text))
    print('lent ordered: %d of %d programs read the value as it was' % (good, count))
    if good != count or count == 0:
        return 1
    print('lent_ordered_fuzz OK')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
