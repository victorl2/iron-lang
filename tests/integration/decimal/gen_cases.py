#!/usr/bin/env python3
"""Reference cases for the Decimal type (#1900), from Python's decimal.

    gen_cases.py SEED COUNT > cases.txt

Writes about COUNT lines per operation (and per rounding mode where the
operation takes one). Each line is `op|argument|...|expected`; reference.iron
runs the operation and compares. Every expected value is computed here with
Python's decimal at a precision that makes every intermediate exact (or with
integers and fractions for the Float conversions), never with the algorithm
of src/stdlib/decimal.iron.

A Decimal of Iron is sign, coefficient 0..2^64-1 and scale 0..18. An
operation whose result does not fit that is `Overflow`.
"""
import random
import struct
import sys
from decimal import (ROUND_CEILING, ROUND_DOWN, ROUND_FLOOR, ROUND_HALF_EVEN,
                     ROUND_HALF_UP, Context, Decimal)
from fractions import Fraction

MAX = 2**64 - 1
# 400 digits hold every sum, product and Float exactly (the largest Float has
# 309 digits before the point). A quotient is cut at 400 digits before it is
# rounded to its scale; that cannot change the result, because a quotient of
# two coefficients below 2^64 that is not exactly at a tie is further than
# 10^-60 from one.
CTX = Context(prec=400, Emax=10**6, Emin=-10**6, traps=[])
MODES = [("HalfEven", ROUND_HALF_EVEN), ("HalfUp", ROUND_HALF_UP),
         ("TowardZero", ROUND_DOWN), ("Floor", ROUND_FLOOR),
         ("Ceiling", ROUND_CEILING)]


def text(d):
    """The text Iron prints for a Decimal held by Python: no exponent, the
    scale kept, no sign on a zero."""
    sign, digits, exp = d.as_tuple()
    assert exp <= 0
    s = "".join(map(str, digits)).lstrip("0") or "0"
    places = -exp
    if places:
        s = s.rjust(places + 1, "0")
        s = s[:-places] + "." + s[-places:]
    if sign and any(digits):
        s = "-" + s
    return s


def fits(d):
    assert d.is_finite(), d
    return int("".join(map(str, d.as_tuple().digits))) <= MAX


def result(d, places):
    """`d`, which is exact at `places`, as Iron reports it."""
    q = CTX.quantize(d, Decimal(1).scaleb(-places, CTX))
    assert q == d
    return text(q) if fits(q) else "Overflow"


def rounded(d, places, mode):
    q = d.quantize(Decimal(1).scaleb(-places, CTX), rounding=mode, context=CTX)
    return text(q) if fits(q) else "Overflow"


def signed(bits):
    """The 64 bits of a Float as the Int with the same bits."""
    return bits - 2**64 if bits >= 2**63 else bits


def make(coefficient, places, negative):
    d = Decimal(coefficient).scaleb(-places, CTX)
    return CTX.copy_negate(d) if negative else d


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)

    def coefficient(self):
        r = self.r
        k = r.random()
        if k < 0.10:
            return r.choice([0, 1, 2, 5, 9, 10, MAX, MAX - 1, 2**63, 2**63 - 1,
                             2**63 + 1, 2**32, 2**32 - 1, 2**53, 2**53 + 1,
                             10**19, 10**18, 10**18 - 1, 10**19 - 1,
                             1844674407370955161, 1844674407370955162])
        if k < 0.25:
            # A power of ten times a small number: ties and exact quotients.
            return min(MAX, r.choice([1, 2, 3, 5, 15, 25, 45, 55, 125]) * 10**r.randrange(0, 19))
        if k < 0.35:
            # ...5000, ...4999, ...5001: at and next to a tie.
            z = r.randrange(0, 18)
            base = r.randrange(0, 10**r.randrange(1, 19 - z)) * 10**(z + 1) + 5 * 10**z
            return min(MAX, max(0, base + r.choice([0, 0, -1, 1])))
        if k < 0.45:
            return r.randrange(MAX - 10**r.randrange(1, 19), MAX + 1)
        return r.randrange(0, 10**r.randrange(1, 21)) % (MAX + 1)

    def places(self):
        r = self.r
        k = r.random()
        if k < 0.15:
            return r.choice([0, 18])
        if k < 0.5:
            return r.choice([0, 1, 2, 3, 4, 6, 8])
        return r.randrange(0, 19)

    def value(self):
        c = self.coefficient()
        return make(c, self.places(), self.r.random() < 0.4)

    def small(self):
        """A value of ordinary size: quotients and products that fit."""
        r = self.r
        c = r.randrange(0, 10**r.randrange(1, 12))
        return make(c, r.choice([0, 1, 2, 2, 4, 4, 6, 8]), r.random() < 0.3)

    def operand(self):
        return self.small() if self.r.random() < 0.5 else self.value()

    def near(self, a):
        """A value close to `a` at another scale: sums that cancel."""
        r = self.r
        p = self.places()
        step = make(r.randrange(0, 10**r.randrange(1, 6)), p, r.random() < 0.5)
        b = CTX.add(CTX.copy_negate(a) if r.random() < 0.7 else a, step)
        b = b.quantize(Decimal(1).scaleb(-p, CTX), rounding=ROUND_DOWN, context=CTX)
        return b if fits(b) else self.value()


def parse_cases(g, count, out):
    r = g.r
    fixed = [
        ("", "Empty"), ("   ", "Empty"), ("\t", "Empty"),
        ("-", "Invalid:1"), ("+", "Invalid:1"), (".", "Invalid:1"),
        ("-.", "Invalid:2"), ("1e", "Invalid:2"), ("1e+", "Invalid:3"),
        ("e5", "Invalid:0"), ("1.2.3", "Invalid:3"), ("1 2", "Invalid:2"),
        ("--1", "Invalid:1"), ("1,5", "Invalid:1"), ("0x10", "Invalid:1"),
        ("1_000", "Invalid:1"), ("inf", "Invalid:0"), ("NaN", "Invalid:0"),
        ("-inf", "Invalid:1"), ("12a", "Invalid:2"), (" 7 x", "Invalid:3"),
        ("99999999999999999999x", "Invalid:20"),
        ("0", "0"), ("-0", "0"), ("+0", "0"), ("-0.00", "0.00"), ("00012.50", "12.50"),
        (".5", "0.5"), ("5.", "5"), ("-.5", "-0.5"), (" 42\t", "42"),
        ("1e3", "1000"), ("1E3", "1000"), ("1.5e-3", "0.0015"), ("1.50e1", "15.0"),
        ("1.5e+2", "150"), ("0e-18", "0.000000000000000000"), ("0e-19", "OutOfRange"),
        ("0e99999999999999999999", "0"), ("1e19", "10000000000000000000"),
        ("1e20", "OutOfRange"), ("2e19", "OutOfRange"), ("0.5e20", "OutOfRange"),
        ("0.1e20", "10000000000000000000"),
        ("18446744073709551615", "18446744073709551615"),
        ("-18446744073709551615", "-18446744073709551615"),
        ("18446744073709551616", "OutOfRange"),
        ("18446744073709551620", "OutOfRange"),
        ("184467440737095516150", "OutOfRange"),
        ("1.8446744073709551615", "OutOfRange"),
        ("18.446744073709551615", "18.446744073709551615"),
        ("18.446744073709551616", "OutOfRange"),
        ("0.000000000000000001", "0.000000000000000001"),
        ("0.0000000000000000001", "OutOfRange"),
        ("0.0000000000000000000", "OutOfRange"),
        ("000000000000000000000000000001", "1"),
        ("1e-18", "0.000000000000000001"), ("1e-19", "OutOfRange"),
        ("100e-20", "OutOfRange"),
    ]
    for t, e in fixed:
        out.append(f"parse|{t}|{e}")
    for _ in range(count):
        v = g.value()
        t = text(v)
        k = r.random()
        if k < 0.1:
            t = " " * r.randrange(0, 3) + t + r.choice(["", " ", "\t", "  "])
        elif k < 0.2 and not t.startswith("-"):
            t = "+" + t
        elif k < 0.3:
            # The same number with an exponent: digits d, exponent x.
            x = r.randrange(-6, 7)
            sign, digits, exp = v.as_tuple()
            body = "".join(map(str, digits))
            t = ("-" if sign else "") + body + r.choice("eE") + str(exp + x)
            v = CTX.scaleb(v, x)
            places = max(0, -v.as_tuple().exponent)
            if places > 18:
                out.append(f"parse|{t}|OutOfRange")
                continue
            q = CTX.quantize(v, Decimal(1).scaleb(-places, CTX))
            out.append(f"parse|{t}|{text(q) if fits(q) else 'OutOfRange'}")
            continue
        elif k < 0.4:
            # One character that is not part of a number.
            at = r.randrange(0, len(t) + 1)
            bad = r.choice("x,_ $%é")
            t2 = t[:at] + bad + t[at:]
            if bad == " " and at in (0, len(t)):
                out.append(f"parse|{t2}|{text(v)}")
            elif bad == " " and t[:at] in ("-", "+"):
                out.append(f"parse|{t2}|Invalid:1")
            else:
                out.append(f"parse|{t2}|Invalid:{at + 1 if bad == ' ' else at}")
            continue
        elif k < 0.5:
            # More digits than fit.
            t = t + str(r.randrange(0, 10)) * r.randrange(1, 4) if "." in t else t + "0"
            sign, digits, exp = Decimal(t).as_tuple()
            d = CTX.create_decimal(t)
            if -exp > 18 or not fits(d):
                out.append(f"parse|{t}|OutOfRange")
            else:
                out.append(f"parse|{t}|{text(d)}")
            continue
        out.append(f"parse|{t}|{text(v)}")


def edge_cases(g, out):
    """Cases a random sample does not reach: each was written for one branch
    of decimal.iron and is computed here like every other."""
    r = g.r

    def mul_to(a, b, scale):
        for name, mode in MODES:
            out.append(f"mul_to|{text(a)}|{text(b)}|{scale}|{name}|{rounded(CTX.multiply(a, b), scale, mode)}")

    def div(a, b, scale):
        for name, mode in MODES:
            out.append(f"div|{text(a)}|{text(b)}|{scale}|{name}|{rounded(CTX.divide(a, b), scale, mode)}")

    # A zero divisor at every scale, with either sign written, under a
    # dividend that is zero, small, the largest, and negative: the answer
    # is DivisionByZero before anything else is looked at.
    for places in range(0, 19):
        zero = make(0, places, False)
        for a in (make(0, 0, False), make(0, 18, False), make(1, 0, False), make(1, 18, True),
                  make(MAX, 0, False), make(MAX, 18, True), make(10**18, 18, False)):
            for scale in (0, 1, 17, 18):
                for name, _ in MODES:
                    out.append(f"div|{text(a)}|{text(zero)}|{scale}|{name}|DivisionByZero")
    for name, _ in MODES:
        out.append(f"div|1|-0|0|{name}|DivisionByZero")
        out.append(f"div|-1.5|-0.00|2|{name}|DivisionByZero")
        out.append(f"div|0|0e5|2|{name}|DivisionByZero")

    # A product of 21 to 37 digits that drops k of them, where the dropped
    # part is exactly a half, or a half and a little: the coefficient b is
    # odd and not a multiple of 5, and a is solved for.
    made = 0
    while made < 400:
        k = r.randrange(20, 37)
        t = r.choice([0, 0, 1, r.randrange(1, 10**(k - 18))])
        b = r.randrange(10**8, 10**19) | 1
        if b % 5 == 0:
            continue
        low = 5 * 10**(k - 1) + t
        a = low * pow(b, -1, 10**k) % 10**k
        a += 10**k * r.randrange(0, 3)
        if a > MAX or b > MAX:
            continue
        pa = r.randrange(max(0, k - 18), 19)
        pb = r.randrange(max(0, k - pa), 19)
        if pa + pb - k > 18:
            continue
        mul_to(make(a, pa, r.random() < 0.5), make(b, pb, r.random() < 0.5), pa + pb - k)
        made += 1

    # A product just above the largest coefficient times 10^k: the quotient
    # is the largest coefficient and rounding it up does not fit.
    for k in range(1, 19):
        for b in range(10**k + 1, 10**k + 40):
            for rem in (1, 5 * 10**(k - 1) - 1, 5 * 10**(k - 1), 5 * 10**(k - 1) + 1, 10**k - 1):
                p = MAX * 10**k + rem
                if p % b == 0 and p // b <= MAX:
                    mul_to(make(p // b, 0, False), make(b, k, False), 0)
                    mul_to(make(p // b, 0, True), make(b, k, False), 0)

    # A quotient just above the largest coefficient.
    for j in range(0, 400):
        a = MAX - j
        for b in range(a * 10**18 // MAX - 1, a * 10**18 // MAX + 2):
            if 0 < b <= MAX:
                div(make(a, 0, j % 3 == 0), make(b, 18, False), 0)

    # A numerator of 2^128 or a little more, whose high word times the
    # second power of ten does not overflow alone.
    for p in (100, 1000, 10**6, 10**12, 10**18):
        high = MAX // p
        for part in (2, 3, 5, 7):
            a = ((high << 64) + (part << 61)) // 10**18 + 1
            if a <= MAX:
                k2 = len(str(p)) - 1
                for b in (MAX, MAX - 1, 2**63, 10**19):
                    div(make(a, 0, False), make(b, k2, False), 18)

    # A divisor above every coefficient once scaled, at and next to twice
    # the dividend.
    for b in range(19, 37):
        for step in (-1, 0, 1):
            a = b * 5 * 10**17 + step
            if a <= MAX:
                div(make(a, 18, False), make(b, 0, False), 0)
                div(make(a, 18, True), make(b, 0, False), 0)

    # Powers of two as Floats: every one is exact in binary and has up to
    # 80 digits after the point in decimal.
    for e in range(-80, 70):
        bits = (1023 + e) << 52
        for extra in (0, 1, 1 << 51, (1 << 52) - 1):
            f = struct.unpack("<d", struct.pack("<Q", bits | extra))[0]
            for scale in (0, 1, 17, 18):
                for name, mode in MODES:
                    out.append(f"from_float|{signed(bits | extra)}|{scale}|{name}|{rounded(Decimal(f), scale, mode)}")


def main():
    seed, count = int(sys.argv[1]), int(sys.argv[2])
    g = Gen(seed)
    r = g.r
    out = []
    parse_cases(g, count, out)
    edge_cases(g, out)

    for _ in range(count):
        a = g.operand()
        b = g.near(a) if r.random() < 0.3 else g.operand()
        places = max(-a.as_tuple().exponent, -b.as_tuple().exponent)
        out.append(f"add|{text(a)}|{text(b)}|{result(CTX.add(a, b), places)}")
        out.append(f"sub|{text(a)}|{text(b)}|{result(CTX.subtract(a, b), places)}")
        order = CTX.compare(a, b)
        out.append(f"cmp|{text(a)}|{text(b)}|{int(order)}")
        # The same value at another scale compares equal and hashes alike.
        more = -a.as_tuple().exponent + r.randrange(0, 19)
        if more <= 18:
            same = CTX.quantize(a, Decimal(1).scaleb(-more, CTX))
            if fits(same):
                out.append(f"cmp|{text(a)}|{text(same)}|0")
        out.append(f"neg|{text(a)}|{text(CTX.minus(a) if a else a)}")
        out.append(f"abs|{text(a)}|{text(CTX.abs(a))}")

    for _ in range(count):
        a, b = g.operand(), g.operand()
        places = -a.as_tuple().exponent - b.as_tuple().exponent
        exact = CTX.multiply(a, b)
        out.append(f"mul|{text(a)}|{text(b)}|{result(exact, places) if places <= 18 else 'Overflow'}")

    for name, mode in MODES:
        for _ in range(count):
            a, b = g.operand(), g.operand()
            scale = g.places()
            out.append(f"mul_to|{text(a)}|{text(b)}|{scale}|{name}|{rounded(CTX.multiply(a, b), scale, mode)}")
        for _ in range(count):
            a, b = g.operand(), g.operand()
            if r.random() < 0.2:
                b = make(r.choice([1, 2, 3, 4, 6, 7, 8, 9, 11, 16, 25, 125, 3 * 10**r.randrange(0, 18)]),
                         g.places(), r.random() < 0.3)
            if not b:
                # A zero divisor is an error value for every dividend. The
                # scale is not drawn, so the cases after this one are the
                # ones the generator wrote before it had this case.
                out.append(f"div|{text(a)}|{text(b)}|{len(out) % 19}|{name}|DivisionByZero")
                continue
            scale = g.places()
            out.append(f"div|{text(a)}|{text(b)}|{scale}|{name}|{rounded(CTX.divide(a, b), scale, mode)}")
        for _ in range(count):
            a = g.value()
            scale = g.places()
            have = -a.as_tuple().exponent
            exact = rounded(a, scale, mode)
            out.append(f"rescale|{text(a)}|{scale}|{name}|{exact}")
            out.append(f"round|{text(a)}|{scale}|{name}|{exact if scale < have else text(a)}")
            n = int(a.quantize(Decimal(1), rounding=mode, context=CTX))
            out.append(f"to_int|{text(a)}|{name}|{n if -2**63 <= n < 2**63 else 'Overflow'}")
            n = int(CTX.scaleb(a, scale).quantize(Decimal(1), rounding=mode, context=CTX))
            out.append(f"to_scaled|{text(a)}|{scale}|{name}|{n if -2**63 <= n < 2**63 else 'Overflow'}")
        for _ in range(count):
            k = r.random()
            if k < 0.05:
                bits = r.choice([0, 1 << 63, 0x7FF0000000000000, 0xFFF0000000000000,
                                 0x7FF8000000000000, 1, 0x000FFFFFFFFFFFFF, 0x0010000000000000,
                                 0x7FEFFFFFFFFFFFFF, 0x43F0000000000000, 0x43EFFFFFFFFFFFFF,
                                 0xC3F0000000000000])
            elif k < 0.35:
                # A decimal written as a Float: 0.1, 2.675, 1234.5.
                f = r.randrange(0, 10**r.randrange(1, 17)) / 10**r.randrange(0, 12)
                bits = struct.unpack("<Q", struct.pack("<d", -f if r.random() < 0.3 else f))[0]
            elif k < 0.5:
                # A binary tie: an odd multiple of a power of two.
                f = (2 * r.randrange(0, 2**20) + 1) / 2**r.randrange(1, 30)
                bits = struct.unpack("<Q", struct.pack("<d", -f if r.random() < 0.3 else f))[0]
            elif k < 0.8:
                # Any exponent a result can come from, and some it cannot.
                bits = (r.getrandbits(1) << 63) | (r.randrange(1023 - 70, 1023 + 68) << 52) | r.getrandbits(52)
            else:
                bits = r.getrandbits(64)
            f = struct.unpack("<d", struct.pack("<Q", bits))[0]
            scale = g.places()
            if f != f or f in (float("inf"), float("-inf")):
                expected = "NotFinite"
            else:
                expected = rounded(Decimal(f), scale, mode)
            out.append(f"from_float|{signed(bits)}|{scale}|{name}|{expected}")

    for _ in range(count):
        a = g.value()
        sign, digits, exp = a.as_tuple()
        f = float(Fraction(int("".join(map(str, digits))), 10**-exp))
        if sign and f != 0.0:
            f = -f
        bits = struct.unpack("<Q", struct.pack("<d", f))[0]
        out.append(f"to_float|{text(a)}|{signed(bits)}")
        n = r.choice([0, 1, -1, 2**63 - 1, -2**63, -2**63 + 1]) if r.random() < 0.1 \
            else r.randrange(-2**63, 2**63) >> r.randrange(0, 64)
        scale = g.places()
        out.append(f"from_int|{n}|{n}")
        out.append(f"from_scaled|{n}|{scale}|{text(make(abs(n), scale, n < 0))}")

    sys.stdout.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
