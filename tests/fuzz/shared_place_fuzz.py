#!/usr/bin/env python3
"""Random functions whose `var` parameters are places they also write by name
(#4027), built with the optimization of the LIR and without it.

Each function has two `var` parameters and is called with globals, fields of
globals, elements of global lists and arrays, or locals, often the same place
twice. It assigns, compares, indexes and loops over the parameters and the
globals at random, and calls code that changes them. Both builds must print
the same and stop at the same check. The borrow checker is off: it refuses
two parameters that are one place, and a build without it must be right too.
(At 605d27f5, 70 of the seeds 1000 to 1149 differed.)

Usage: shared_place_fuzz.py IRONC [--first SEED] [--count N] [--jobs N] [--print SEED]
"""
import argparse, collections, concurrent.futures, os, random, subprocess, sys, tempfile

PRELUDE = '''object C {
    var n: Int
    var m: Int
    init(n: Int, m: Int) {
        self.n = n
        self.m = m
    }
    func poke(var a: Int, k: Int) -> Int {
        a = k
        self.n = k + 1
        val r = a
        a = r + 2
        return self.n + self.m
    }
}
object W {
    var c: C
    var l: [Int]
    init(c: C) {
        self.c = c
        self.l = [5, 6, 7, 8]
    }
}
var N = 1
var K = 2
var L = [1, 2, 3, 4]
var F: [Int; 4] = [4, 3, 2, 1]
var G = C(3, 4)
var O = W(C(5, 6))
var H = shared C(7, 8)
var LC = [C(1, 2), C(3, 4)]
func bump(k: Int) {
    N = N + k
    G.m = G.m + N
}
'''
PLACES = ['N', 'K', 'L[1]', 'L[0]', 'F[0]', 'F[2]', 'G.n', 'G.m', 'O.c.n', 'O.c.m', 'O.l[1]', 'H.n', 'H.m',
          'LC[0].n', 'LC[1].m']


class Body:
    """The statements of one function."""

    def __init__(self, r):
        self.r, self.lines, self.temps = r, [], 0

    def place(self, params):
        return self.r.choice(['a', 'b'] + PLACES if self.r.random() < params else ['a', 'b'])

    def index(self):
        if self.r.random() < .97:
            return f'(({self.r.choice(["a", "b", "N", "G.n", "L[1]", "F[0]"])}) % 4 + 4) % 4'
        return self.r.choice(['a', 'b', 'N'])

    def value(self):
        k = self.r.random()
        if k < .25: return str(self.r.randint(0, 9))
        if k < .35 and self.temps: return f't{self.r.randrange(self.temps)}'
        if k < .45: return f'L[{self.index()}]'
        return self.place(.5)

    def block(self, depth):
        for _ in range(self.r.randint(1, 3)):
            self.statement(depth + 1)

    def statement(self, depth):
        r, put, v = self.r, lambda text: self.lines.append('    ' * depth + text), self.value
        k = r.random()
        if k < .45: put(f'{self.place(.6)} = {v()} {r.choice("+-*")} {v()}')
        elif k < .60: put(f'{self.place(1)} += {v()}')
        elif k < .63: put(f'G = C({v()}, {v()})')
        elif k < .66: put(f'O.c = C({v()}, {v()})')
        elif k < .69: put(f'LC[1] = C({v()}, {v()})')
        elif k < .72: put(f'bump({v()})')
        elif k < .75: put(f'L[{self.index()}] = {v()}')
        elif k < .77: put(f'F = [{v()}, {v()}, {v()}, {v()}]')
        elif k < .79: put(f'println("{{G.poke({self.place(1)}, {v()})}}")')
        elif k < .86 and depth < 3:
            put(f'if {v()} > {v()} {{')
            self.block(depth)
            put('}')
        elif k < .93 and depth < 3:
            counter = r.choice(['a', 'N', 'G.n'])
            put(f'{counter} = 0')
            put(f'while {counter} < {r.choice(["b", "K", "6", "F[1]"])} and rounds < 12 {{')
            put(f'    println("{{{counter} * 3}}")')
            self.block(depth)
            put(f'    {counter} += 1')
            put('    rounds += 1')
            put('}')
        elif depth == 1:
            put(f'val t{self.temps} = {v()}')
            self.temps += 1
        else: put(f'println("{{{self.place(1)}}}")')


def program(seed):
    r = random.Random(seed)
    parts, calls = [PRELUDE], ''
    shown = ' '.join('{' + p + '}' for p in ['a', 'b'] + PLACES)
    for i in range(4):
        body = Body(r)
        for _ in range(r.randint(6, 16)):
            body.statement(1)
        parts.append(f'func f{i}(var a: Int, var b: Int) {{\n    var rounds = 0\n    println("{{rounds}}")\n' +
                     '\n'.join(body.lines) + f'\n    println("{shown}")\n}}\n')
    for i in range(4):
        for _ in range(2):
            calls += f'    f{i}({r.choice(PLACES + ["x"])}, {r.choice(PLACES + ["y"])})\n'
    return ''.join(parts) + 'func main() {\n    var x = 3\n    var y = 1\n' + calls + '}\n'


def run(cmd, where, limit):
    return subprocess.run(cmd, cwd=where, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=limit)


def check(ironc, seed):
    """(verdict, detail): 'same', 'stops alike', or what is wrong."""
    with tempfile.TemporaryDirectory(prefix='iron-shared-place-') as where:
        with open(os.path.join(where, 'p.iron'), 'w') as f:
            f.write(program(seed))
        ran = []
        for mode in ([], ['--no-optimize']):
            built = run([ironc, 'build', '--dev', '--borrow-check=off', *mode, 'p.iron', '-o', 'p.out'], where, 120)
            if built.returncode:
                return 'WRONG', 'does not build: ' + (built.stdout + built.stderr)[:600]
            done = run([os.path.join(where, 'p.out')], where, 60)
            ran.append((done.returncode, done.stdout, done.stderr))
        if ran[0] == ran[1]:
            return ('stops alike' if ran[0][0] else 'same'), ''
        for a, b in zip((ran[0][1] + ran[0][2]).split('\n'), (ran[1][1] + ran[1][2]).split('\n')):
            if a != b:
                return 'WRONG', f'optimized: {a}\n  not optimized: {b}'
        return 'WRONG', f'exit {ran[0][0]} and {ran[1][0]}'


def main():
    args = argparse.ArgumentParser()
    args.add_argument('ironc')
    args.add_argument('--first', type=int, default=1000)
    args.add_argument('--count', type=int, default=100)
    args.add_argument('--jobs', type=int, default=4)
    args.add_argument('--print', type=int, dest='show')
    opts = args.parse_args()
    if opts.show is not None:
        print(program(opts.show), end='')
        return 0
    ironc = os.path.abspath(opts.ironc)
    count = collections.Counter()
    seeds = range(opts.first, opts.first + opts.count)
    with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
        for seed, (verdict, detail) in zip(seeds, pool.map(lambda s: check(ironc, s), seeds)):
            count[verdict] += 1
            if verdict == 'WRONG':
                print(f'seed {seed}: {detail}')
    print(f'{opts.count} programs: {dict(count)}')
    return 1 if count['WRONG'] or not count['same'] else 0


if __name__ == '__main__':
    sys.exit(main())
