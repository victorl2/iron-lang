#!/usr/bin/env python3
"""Two pointers to one element of an array are equal, whatever holds the
array (#4308).

Each read of an element of an array in a `val` or in a parameter given by
value was a temporary of its own, and a pointer made of it was the address
of that temporary. And a pointer that is kept carries another generation
than one lent to a call, which made the two unequal for a `var` too.

Cells: how the array is held (H, and the parameters, captures, `for`
variables and globals of `prog`), which part of it the pointers are made of
(A), where the code stands (function, `if`, loop, lambda) and how the two
pointers are made (both in the call, one kept, both kept). Every cell prints
`true`, with the value read through the pointer. One program holds them all;
it is built with the checker on, strict and off, and without the optimizer.

Usage: matrix.py IRONC WORK_DIR [-j N]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRE='''object Q {
    var n: Int
    init(n: Int) { self.n = n }
}
object P {
    var x: Int
    var q: Q
    init(x: Int) { self.x = x  self.q = Q(x + 100) }
}
object In {
    var a: [P; 2]
    var t: P
    init(x: Int) { self.a = [P(x), P(x + 1)]  self.t = P(x + 2) }
}
object Out {
    var i: In
    init(x: Int) { self.i = In(x) }
}
enum Arr {
    Has([P; 2]),
    No,
}
func same(a: *P, b: *P) -> Bool { return a == b }
func sameq(a: *Q, b: *Q) -> Bool { return a == b }
func px(a: *P) -> Int { return a.x }
func qx(a: *Q) -> Int { return a.n }
func mka(x: Int) -> [P; 2] { return [P(x), P(x + 1)] }
func mkb(x: Int) -> [P; <=3] { return [P(x), P(x + 1)] }
func mki(x: Int) -> In { return In(x) }
func mko(x: Int) -> In? { if x > 99 { return null }  return In(x) }
func mkoa(x: Int) -> [P; 2]? { if x > 99 { return null }  return [P(x), P(x + 1)] }
func mke(x: Int) -> Arr { if x > 99 { return Arr.No }  return Arr.Has([P(x), P(x + 1)]) }
'''
# name, statements (val called z), base place of a [P;2], guard
H=[
('lit','val z: [P; 2] = [P(5), P(6)]','z',None),
('lit_var','var z: [P; 2] = [P(5), P(6)]','z',None),
('call','val z = mka(5)','z',None),
('bvec','val z = mkb(5)','z',None),
('bveclit','val z: [P; <=3] = [P(5), P(6)]','z',None),
('copy','var o = mka(5)\nval z = o\no = mka(20)','z',None),
('copyval','val o = mka(5)\nval z = o','z',None),
('copyfield','var o = In(5)\nval z = o.a\no = In(20)','z',None),
('copyvalfield','val o = In(5)\nval z = o.a','z',None),
('valcopyelem','val o: [[P; 2]; 2] = [mka(4), mka(5)]\nval z = o[1]','z',None),
('obj','val z = In(5)','z.a',None),
('objcall','val z = mki(5)','z.a',None),
('objvar','var z = In(5)','z.a',None),
('objcopy','var o = In(5)\nval z = o\no = In(20)','z.a',None),
('deep','val z = Out(5)','z.i.a',None),
('nest','val z: [[P; 2]; 2] = [mka(4), mka(5)]','z[1]',None),
('nesti','val z: [[P; 2]; 2] = [mka(4), mka(5)]','z[j]',None),
('objarr','val z: [In; 2] = [In(4), In(5)]','z[1].a',None),
('tupdes','val (k, z) = (1, mka(5))','z',None),
('opt','val z = mko(5)','z.a','z != null'),
('opta','val z = mkoa(5)','z','z != null'),
('optvar','var z = mko(5)','z.a','z != null'),
('enum','val e = mke(5)','z','MATCH'),
('enumcall','','z','MATCHC'),
('heap','val z = heap In(5)','z.a',None),
('shared','val z = shared In(5)','z.a',None),
]
A=[('e','{b}[0]','P',5),('i','{b}[i]','P',5),('f','{b}[0].q','Q',105),('fi','{b}[i].q','Q',105)]
def body(h,a,cell):
    n,pre,base,g=h; an,pl,t,v=a; pl=pl.format(b=base); q='q' if t=='Q' else ''
    rd='qx' if t=='Q' else 'px'
    use=[f'println("{cell} direct {{same{q}({pl}, {pl})}} {{{rd}({pl}) == {v}}}")',
         f'val p: *{t} = {pl}', f'println("{cell} bound {{same{q}(p, {pl})}} {{{rd}(p) == {v}}}")',
         f'val r: *{t} = {pl}', f'println("{cell} two {{p == r}}")']
    s=pre.split('\n') if pre else []
    if g=='MATCH' or g=='MATCHC':
        s+=[f'match {"e" if g=="MATCH" else "mke(5)"} {{','    Arr.Has(z) -> {']+['        '+u for u in use]+['    }','    Arr.No -> {}','}']
    elif g: s+=[f'if {g} {{']+['    '+u for u in use]+['}']
    else: s+=use
    return s
def ind(l,k): return [' '*4*k+x for x in l]
def prog(hs,as_):
    out=[PRE]; main=[]; k=0; marks={}
    def fn(name,lines):
        out.append('\n'.join([f'func {name}(i: Int, j: Int) {{']+ind(lines,1)+['}'])); main.append(f'    {name}(0, 1)')
    for h in hs:
        for a in as_:
            c=f'{h[0]}.{a[0]}'
            k+=1
            fn(f'f{k}',body(h,a,c+'.fn'))
            fn(f'g{k}',['if i == 0 {']+ind(body(h,a,c+'.if'),1)+['}'])
            fn(f'h{k}',['for w in range(2) {']+ind(body(h,a,c+'.loop'),1)+['}'])
            fn(f'l{k}',['val fx = func() {']+ind(body(h,a,c+'.lam'),1)+['}','fx()'])
    # other holders
    for a in as_:
        an,pl,t,v=a; q='q' if t=='Q' else ''
        for nm,ty,b,arg in (('param','[P; 2]','z','mka(5)'),('parami','In','z.a','In(5)'),('paramo','Out','z.i.a','Out(5)')):
            p=pl.format(b=b); k+=1
            out.append(f'func f{k}(z: {ty}, i: Int) {{\n    println("{nm}.{an} direct {{same{q}({p}, {p})}}")\n    val p: *{t} = {p}\n    println("{nm}.{an} bound {{same{q}(p, {p})}}")\n}}')
            main.append(f'    f{k}({arg}, 0)')
        p=pl.format(b='z'); k+=1
        out.append(f'func f{k}(i: Int) {{\n    val z = mka(5)\n    val fx = func() {{ println("capture.{an} direct {{same{q}({p}, {p})}}") }}\n    fx()\n    val o: [[P; 2]; 2] = [mka(5), mka(5)]\n    for z in o {{ println("forvar.{an} direct {{same{q}({p}, {p})}}") }}\n}}'); main.append(f'    f{k}(0)')
        for nm,g,gb in (('glob','GA','GA'),('globi','GI','GI.a')):
            p=pl.format(b=gb); k+=1
            out.append(f'func f{k}(i: Int) {{ println("{nm}.{an} direct {{same{q}({p}, {p})}}") }}'); main.append(f'    f{k}(0)')
    out.append('val GA: [P; 2] = [P(5), P(6)]\nval GI = In(5)')
    return '\n'.join(out+['func main() {']+main+['}'])+'\n'


MODES = {'on': [], 'strict': ['--borrow-check=strict'], 'off': ['--borrow-check=off'],
         'plain': ['--borrow-check=off', '--no-optimize']}


def run(ironc, work, mode, text):
    d = os.path.join(work, mode)
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, 'cells.iron')
    with open(src, 'w') as f:
        f.write(text)
    b = subprocess.run([ironc, 'build'] + MODES[mode] + [src, '-o', os.path.join(d, 'cells')],
                       cwd=d, capture_output=True, text=True)
    if b.returncode:
        return [f'{mode}: does not build: {(b.stdout + b.stderr)[:2000]}'], 0
    r = subprocess.run([os.path.join(d, 'cells')], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    bad = [f'{mode}: {l}' for l in lines if 'false' in l or 'true' not in l]
    if r.returncode:
        bad.append(f'{mode}: exit {r.returncode}: {r.stderr[:500]}')
    return bad, len(lines)


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    text = prog(H, A)
    want = text.count('println(') + sum(l.count('println(') for l in looped(text))
    with ThreadPoolExecutor(jobs) as ex:
        res = list(ex.map(lambda m: run(ironc, work, m, text), MODES))
    bad = [b for r in res for b in r[0]]
    counts = {n for _, n in res}
    if counts != {want}:
        bad.append(f'lines printed {sorted(counts)}, expected {want}')
    for b in bad[:40]:
        print('FAIL', b)
    print(f'pointer_identity {"FAILED" if bad else "OK"}: {want} lines in {len(MODES)} modes, {len(bad)} wrong')
    return 1 if bad else 0


def looped(text):
    """The lines that run twice: the bodies of `for w` loops and `for z in o`."""
    out, depth = [], None
    for l in text.splitlines():
        k = len(l) - len(l.lstrip())
        if depth is not None and l.strip() and k <= depth:
            depth = None
        if depth is not None or l.strip().startswith('for z in o'):
            out.append(l)
        if l.strip().startswith('for w in'):
            depth = k
    return out


if __name__ == '__main__':
    sys.exit(main())
