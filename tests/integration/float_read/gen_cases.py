#!/usr/bin/env python3
"""Texts of numbers with the bits of the Float nearest to each, for
reference.iron: one `<bits in hexadecimal> <text>` a line. For a number past
the largest Float `-` is in place of the bits, for a text that is not a number
`!` and the position (in characters) of what is wrong with it, for one
without text `!`.

usage: gen_cases.py SEED COUNT      COUNT is the size of each group

The bits are Python's float(), which rounds correctly (David Gay's strtod).
For a sample they are computed a second time from exact fractions.
"""
import math
import random
import re
import struct
import sys
from fractions import Fraction

sys.stdout.reconfigure(encoding="utf-8")
seed, count = int(sys.argv[1]), int(sys.argv[2])
rng = random.Random(seed)
MAX = 0x7FEFFFFFFFFFFFFF


def bits_of(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def exact(bits):
    """The value of a positive Float (or of 2^1024 for infinity) as m, e: m * 2^e."""
    power, fraction = bits >> 52, bits & ((1 << 52) - 1)
    return (fraction, -1074) if power == 0 else (fraction | 1 << 52, power - 1075)


def decimal(m, e):
    """m * 2^e written out: its digits and the power of ten of the last."""
    return (str(m << e), 0) if e >= 0 else (str(m * 5 ** -e), e)


def nearest(digits, power):
    """The bits of the Float nearest to digits * 10^power, by definition."""
    value = Fraction(int(digits)) * Fraction(10) ** power
    low, high = 0, MAX + 1
    while high - low > 1:
        middle = (low + high) // 2
        m, e = exact(middle)
        if Fraction(m) * Fraction(2) ** e <= value:
            low = middle
        else:
            high = middle
    m, e = exact(low)
    half = Fraction(2 * m + 1) * Fraction(2) ** (e - 1)
    return low if value < half or (value == half and low % 2 == 0) else low + 1


checked = 0


def emit(digits, power):
    """One number, written in one of the ways it can be."""
    global checked
    form = rng.randrange(4)
    if form == 0 or abs(power) > 400:
        text = f"{digits}e{power}"
    elif form == 1:
        at = rng.randrange(len(digits) + 1)
        text = f"{digits[:at]}.{digits[at:]}E{'+' if power + len(digits) - at >= 0 and rng.random() < 0.5 else ''}{power + len(digits) - at}"
    elif power >= 0:
        text = digits + "0" * power + ("." if form == 2 else ".0")
    elif -power < len(digits):
        text = digits[:power] + "." + digits[power:]
    else:
        text = "0." + "0" * (-power - len(digits)) + digits
    if form == 3 and rng.random() < 0.3:
        text = "0" * rng.randrange(1, 25) + text
    line(text)
    if checked < 300 and len(digits) < 900 and rng.random() < 0.02:
        checked += 1
        want = nearest(digits, power)
        got = bits_of(float(text))
        if want != got:
            sys.exit(f"gen_cases.py: float({text!r}) is not the nearest Float")


def wrong(text):
    """The position of the first character that is not part of a number, None
    when there is none, -1 when there is no text (manual 9.2)."""
    start = len(text) - len(text.lstrip(" \t"))
    if start == len(text):
        return -1
    word = re.compile(r"-?inf|NaN").match(text, start)
    if word:
        at = word.end()
    else:
        at = re.compile(r"[+-]?").match(text, start).end()
        number = re.compile(r"[0-9]+(\.[0-9]*)?|\.[0-9]+").match(text, at)
        if not number:
            return at
        at = number.end()
        exponent = re.compile(r"[eE][+-]?").match(text, at)
        if exponent:
            at = exponent.end()
            digits = re.compile(r"[0-9]+").match(text, at)
            if not digits:
                return at
            at = digits.end()
    rest = re.compile(r"[ \t]*").match(text, at).end()
    return None if rest == len(text) else rest


def any_text(text):
    at = wrong(text)
    if at is None:
        x = float(text)
        print("-" if math.isinf(x) and "inf" not in text else f"{bits_of(x):016x}", text)
    else:
        print("!" if at < 0 else f"!{at}", text)


def line(text):
    x = float(text)
    minus = rng.random() < 0.3
    bits = bits_of(x)
    if bits > MAX:
        print("-", ("-" if minus else "") + text)
    else:
        print(f"{bits | minus << 63:016x}", ("-" if minus else "") + text)


def some_bits():
    kind = rng.randrange(8)
    if kind == 0:
        return rng.randrange(1, 1 << rng.randrange(1, 53))      # below the smallest normal Float
    if kind == 1:
        return MAX - rng.randrange(1 << rng.randrange(1, 60))
    if kind == 2:
        return (rng.randrange(0, 2047) << 52) + rng.choice((-1, 0, 1)) & MAX    # powers of two
    if kind < 6:
        return (rng.randrange(980, 1090) << 52) + rng.getrandbits(52)
    return rng.randrange(MAX)


# Digits on both sides of a point, every length of both; whole numbers.
for whole in range(0, 23):
    for part in range(0, 24):
        for _ in range(max(1, count // 400)):
            digits = "".join(rng.choice("0123456789") for _ in range(whole + part))
            if digits:
                line(digits[:whole] + "." * (part > 0 or rng.random() < 0.2) + digits[whole:])
# Any digits, any exponent.
for _ in range(count):
    emit(str(rng.randrange(1, 10 ** rng.choice((1, 3, 8, 15, 16, 17, 18, 19, 20, 21, 25, 40)))),
         rng.choice((rng.randrange(-30, 30), rng.randrange(-370, 320))))
# A Float with its shortest digits, with 17, and with more.
for _ in range(count):
    x = struct.unpack("<d", struct.pack("<Q", some_bits()))[0]
    line(repr(x) if rng.random() < 0.5 else f"{x:.{rng.choice((14, 15, 16, 17, 18, 19, 24, 60))}e}")
# The middle of two Floats, exactly, and next to it: one more or one less in
# the last digit, a digit far behind it, and the middle cut to N digits (which
# is below it) or cut and with one more in its last digit (above).
for _ in range(count):
    m, e = exact(some_bits())
    digits, power = decimal(2 * m + 1, e - 1)
    kind = rng.randrange(7)
    if kind == 1:
        digits = str(int(digits) + 1)
    elif kind == 2:
        digits = str(int(digits) - 1)
    elif kind == 3:
        zeros = rng.choice((1, 5, 30, 800, 820))
        digits, power = digits + "0" * zeros + rng.choice("019"), power - zeros - 1
    elif kind >= 4:
        keep = rng.choice((17, 18, 19, 20, 21, 30, 100, 700, 766, 767, 768, 799, 800, 801))
        if keep < len(digits):
            power += len(digits) - keep
            digits = digits[:keep]
            if kind == 6:
                digits = str(int(digits) + 1)
    emit(digits, power)
# Numbers of 19 digits or fewer nearest to a middle, by continued fractions:
# what decides whether the product with the power of five was enough.
for _ in range(count // 10):
    power = rng.randrange(-342, 309)
    scale = Fraction(10) ** power
    m, e = exact(bits_of(float(f"{rng.randrange(10**18, 10**19)}e{power}")) & MAX)
    if m == 0 or m >> 52 == 0 or e > 971:
        continue
    # w * 10^power near (2k + 1) * 2^(e - 1): w / (2k + 1) near 2^(e - 1) / 10^power.
    ratio = Fraction(2) ** (e - 1) / scale
    x, a0, a1, b0, b1 = ratio, 0, 1, 1, 0
    while True:
        whole = x.numerator // x.denominator
        a0, a1, b0, b1 = a1, whole * a1 + a0, b1, whole * b1 + b0
        if a1 >= 10 ** 19 or b1 >= 1 << 54:
            break
        if b1 % 2 and a1:
            for w in (a1, a1 * 3, a1 * 5):
                if w < 10 ** 19:
                    line(f"{w}e{power}")
        if x == whole:
            break
        x = 1 / (x - whole)
# A number with a few characters changed: mostly not a number any more.
for _ in range(count):
    x = struct.unpack("<d", struct.pack("<Q", some_bits()))[0]
    text = rng.choice((lambda: repr(x), lambda: f"{x:.17g}", lambda: f"{rng.uniform(-999, 999):.{rng.randrange(17)}f}",
                       lambda: str(rng.randrange(1 << 64)), lambda: rng.choice(("inf", "-inf", "NaN", "", "-", "."))))()
    for _ in range(rng.randrange(4)):
        at = rng.randrange(len(text) + 1)
        text = text[:at] + rng.choice((" ", "\t", "+", "-", ".", "e", "E", "0", "9", "5", "x", "/", ":", "i", "N", "\x00", "\x7f", "\u00e9", "\u20ac", "")) + text[at + rng.randrange(2):]
    any_text(text)
