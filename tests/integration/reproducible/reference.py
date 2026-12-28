#!/usr/bin/env python3
"""The independent side of reproducible.sh (#3271): what reference.iron and
mrg32k3a.iron must print, from the definitions in the manual (9.4.1, 9.4.2)
written again in plain Python. Python's floats are the same IEEE 754
doubles and it computes one operation at a time, so the floats agree to the
bit. Nothing here is taken from the library.

  reference.py main        the lines of reference.iron
  reference.py mrg32k3a    the lines of mrg32k3a.iron
"""
import math
import struct
import sys
from decimal import ROUND_HALF_UP, Decimal

MASK = (1 << 64) - 1
PART = 4096


def bits(x):
    return str(struct.unpack("<Q", struct.pack("<d", x))[0])


def signed(word):
    return word - (1 << 64) if word >> 63 else word


def philox(counter, key):
    c, k = list(counter), list(key)
    for _ in range(10):
        p0, p1 = 0xD2E7470EE14C6C93 * c[0], 0xCA5A826395121157 * c[2]
        c = [(p1 >> 64) ^ c[1] ^ k[0], p1 & MASK, (p0 >> 64) ^ c[3] ^ k[1], p0 & MASK]
        k = [(k[0] + 0x9E3779B97F4A7C15) & MASK, (k[1] + 0xBB67AE8584CAA73B) & MASK]
    return c


# The known answers of philox4x64-10 that its authors publish with the
# Random123 library.
KNOWN = [
    ([0] * 4, [0] * 2, "16554d9eca36314c db20fe9d672d0fdc d7e772cee186176b 7e68b68aec7ba23b"),
    ([MASK] * 4, [MASK] * 2, "87b092c3013fe90b 438c3c67be8d0224 9cc7d7c69cd777b6 a09caebf594f0ba0"),
    ([0x243F6A8885A308D3, 0x13198A2E03707344, 0xA4093822299F31D0, 0x082EFA98EC4E6C89],
     [0x452821E638D01377, 0xBE5466CF34E90C6C],
     "a528f45403e61d95 38c72dbd566e9788 a5a1610e72fd18b5 57bd43b5e52b7fe6"),
]


class Stream:
    def __init__(self, seed, trial, replication):
        self.key = (seed, trial, replication)
        self.position = 0

    def word(self):
        seed, trial, replication = (v & MASK for v in self.key)
        block = philox([self.position // 4, replication, trial, 0], [seed, 0])
        self.position += 1
        return block[(self.position - 1) % 4]

    def float(self):
        return (self.word() >> 11) / 2.0 ** 53

    def int(self, low, high):
        n = high - low + 1
        while True:
            product = self.word() * n
            if product % (1 << 64) >= (1 << 64) % n:
                return low + (product >> 64)

    def state(self):
        return "iron-random-1 %d %d %d %d" % (*self.key, self.position)


def numbers(trial, n):
    s = Stream(2026, trial, 0)
    out = []
    for _ in range(n):
        u = s.float()
        out.append((u - 0.5) * float(10 ** s.int(0, 7)))
    return out


def total(values):
    t = 0.0
    for v in values:
        t += v
    return t


def dot(a, b):
    return total(x * y for x, y in zip(a, b))


def in_parts(terms):
    """The parallel order: the serial total of each part, then pairs."""
    if not terms:
        return 0.0
    level = [total(terms[i:i + PART]) for i in range(0, len(terms), PART)]
    while len(level) > 1:
        pairs = [level[i] + level[i + 1] for i in range(0, len(level) - 1, 2)]
        level = pairs + ([level[-1]] if len(level) % 2 else [])
    return level[0]


def parallel_dot(a, b):
    return in_parts([x * y for x, y in zip(a, b)])


class Pivot(Exception):
    pass


def solve(a, b):
    n = len(b)
    l = [[0.0] * n for _ in range(n)]
    for i in range(n):
        for j in range(i + 1):
            rest = a[i * n + j]
            for k in range(j):
                rest = rest - l[i][k] * l[j][k]
            if j < i:
                l[i][j] = rest / l[j][j]
            elif rest > 0.0 and math.isfinite(rest):
                l[i][i] = math.sqrt(rest)
            else:
                raise Pivot(i, rest)
    x = list(b)
    for i in range(n):
        for k in range(i):
            x[i] = x[i] - l[i][k] * x[k]
        x[i] = x[i] / l[i][i]
    for i in reversed(range(n)):
        for k in range(i + 1, n):
            x[i] = x[i] - l[k][i] * x[k]
        x[i] = x[i] / l[i][i]
    return x


def rounded(x):
    return int(Decimal(x).quantize(Decimal(1), rounding=ROUND_HALF_UP))


def print_solve(name, a, b):
    try:
        print(" ".join(["solve", name] + [bits(v) for v in solve(a, b)]))
    except Pivot as p:
        print("solve %s pivot %d %s" % (name, p.args[0], bits(p.args[1])))


def streams():
    low, high = -(1 << 63), (1 << 63) - 1
    for seed in (0, 1, -1, high, low):
        for trial in (0, 7, -2):
            for replication in (0, 1, low):
                s = Stream(seed, trial, replication)
                print("words", seed, trial, replication, *(s.word() for _ in range(9)))
    f = Stream(42, 1, 2)
    for _ in range(20):
        print("float", bits(f.float()))
    ranges = [(1, 6), (5, 5), (-5, 5), (low, high), (0, high), (low, 0), (-3, 4), (low, high - 1)]
    for r, (start, end) in enumerate(ranges):
        s = Stream(42, 2, r)
        print("int", start, end, *(s.int(start, end) for _ in range(24)), "|", s.state())


def saved():
    s = Stream(-9, 3, 4)
    for _ in range(50):
        s.int(0, 6148914691236517205)
    print("saved true true", s.state())
    print("restore invalid\n" * 16, end="")
    print("restore unknown iron-random-2")
    print("restore unknown iron-random-10")
    print("restore ok iron-random-1 1 2 3 4611686018427387904")


def reductions():
    for n in (0, 1, 2, 3, 100, 4095, 4096, 4097, 8192, 8193, 12289, 20480, 28000, 40961):
        a, b = numbers(1, n), numbers(2, n)
        print("dot", n, bits(dot(a, b)), bits(parallel_dot(a, b)))
        print("sum", n, bits(total(a)), bits(in_parts(a)))
    part = numbers(1, 50)
    print("part", bits(dot(part[10:20], part[30:40])))
    print("zero 0 0")


def solves():
    for n in (1, 2, 3, 8, 20):
        rows = n + 5
        x = numbers(10 + n, rows * n)
        column = [x[i * rows:(i + 1) * rows] for i in range(n)]
        a = [dot(column[i], column[j]) for i in range(n) for j in range(n)]
        print_solve(str(n), a, numbers(40 + n, n))
    print_solve("empty", [], [])
    print_solve("indefinite", [4.0, 0.0, 0.0, 2.0, 1.0, 0.0, 1.0, 1.0, 9.0], [1.0, 2.0, 3.0])
    print_solve("negative", [-1.0], [1.0])
    print_solve("infinite", [math.inf], [1.0])
    print_solve("overflow", [1.0, 0.0, math.inf, 1.0], [1.0, 1.0])
    print("solve wide dimensions 6 2")
    print("solve no side dimensions 1 0")
    print("solve no matrix dimensions 0 1")
    print("solve nan pivot 1 true")


def study():
    rows, columns = 60, 4
    for trial in (0, 1):
        for replication in range(40):
            s = Stream(77, trial, replication)
            flat = [s.float() - 0.5 for _ in range(rows * columns)]
            x = [flat[i * rows:(i + 1) * rows] for i in range(columns)]
            y = [x[0][r] - 2.0 * x[1][r] + 0.1 * float(s.int(-3, 3)) for r in range(rows)]
            a = [dot(x[i], x[j]) for i in range(columns) for j in range(columns)]
            for i in range(columns):
                a[i * columns + i] += 0.001
            w = solve(a, [dot(x[i], y) for i in range(columns)])
            scores = [rounded(total(w[j] * x[j][r] for j in range(columns)) * 1000.0) for r in range(rows)]
            print("study", trial, replication, s.word(), *scores, "|", sorted(scores)[54])


def fits():
    columns = [numbers(60 + i, 20000) for i in range(3)]
    y = numbers(63, 20000)
    answers = []
    for product in (dot, parallel_dot):
        a = [product(columns[i], columns[j]) for i in range(3) for j in range(3)]
        answers.append(solve(a, [product(columns[i], y) for i in range(3)]))
    for i in range(3):
        print("fit", i, bits(answers[0][i]), bits(answers[1][i]))


def mrg32k3a():
    """L'Ecuyer's combined multiple recursive generator (Operations Research
    47(1), 1999), as his RngStreams package numbers its draws."""
    m1, m2 = 4294967087, 4294944443
    for seed in ([12345] * 6, [1, 2, 3, 4, 5, 6], [m1 - 1, 0, 0, 0, 0, m2 - 1]):
        s = list(seed)
        for i in range(2000):
            p1 = (1403580 * s[1] - 810728 * s[0]) % m1
            p2 = (527612 * s[5] - 1370589 * s[3]) % m2
            s = [s[1], s[2], p1, s[4], s[5], p2]
            z = p1 - p2 if p1 > p2 else p1 - p2 + m1
            if i < 10 or i % 100 == 99:
                print("mrg32k3a", i, z, bits(z * 2.328306549295727688e-10))


def main():
    for counter, key, answer in KNOWN:
        assert " ".join("%016x" % w for w in philox(counter, key)) == answer
    if sys.argv[1] == "mrg32k3a":
        mrg32k3a()
        return
    streams()
    saved()
    reductions()
    solves()
    study()
    fits()


main()
