#!/usr/bin/env python3
"""The independent side of the `binary` module's test (#3267): records that
Python's struct packs, and what a correct reader and writer make of them.

  reference.py gen DIR      writes record.bin, values.txt, bar.bin, trade.bin
                            and a file of records for each of the layouts
                            trade, arrival, quote and depth, and the
                            *.expected files, all of it with struct alone

Nothing here is market data: every value is made up.
"""
import random
import re
import struct
import sys
from pathlib import Path

# name -> (struct format of the number, struct format of its bits)
KINDS = {}
for order, mark in (("le", "<"), ("be", ">")):
    for name, number, bits in (("i16", "h", "H"), ("u16", "H", "H"), ("i32", "i", "I"),
                               ("u32", "I", "I"), ("i64", "q", "Q"), ("u64", "Q", "Q"),
                               ("f32", "f", "I"), ("f64", "d", "Q")):
        KINDS[f"{name}_{order}"] = (mark + number, mark + bits)


def special_floats():
    """Bit patterns a conversion would change: both zeros, the infinities,
    quiet and signalling NaNs with a payload, the ends of each range."""
    return [0, 1 << 63, 0x7FF0000000000000, 0xFFF0000000000000,
            0x7FF8000000000001, 0xFFF8DEADBEEF1234, 0x7FF0000000000001,
            1, 0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF,
            struct.unpack("<Q", struct.pack("<d", 5437.25))[0],
            struct.unpack("<Q", struct.pack("<d", -0.1))[0]]


def special_floats32():
    return [0, 1 << 31, 0x7F800000, 0xFF800000, 0x7FC00001, 0xFFC12345,
            0x7F800001, 1, 0x007FFFFF, 0x00800000, 0x7F7FFFFF]


def make_record(rng):
    """Bytes with the edges of every width at every alignment."""
    out = bytearray()
    for bits in special_floats():
        out += struct.pack("<Q", bits)
        out += bytes(rng.randrange(256) for _ in range(rng.randrange(1, 4)))
    for bits in special_floats32():
        out += struct.pack("<I", bits) + bytes([rng.randrange(256)])
    for n in (-(1 << 63), (1 << 63) - 1):
        out += struct.pack("<q", n) + bytes([rng.randrange(256)])
    for n in (-(1 << 31), (1 << 31) - 1, -1, 0, 1, -559038737):
        out += struct.pack("<i", n) + bytes([rng.randrange(256)])
    out += bytes(rng.randrange(256) for _ in range(120))
    return bytes(out)


def reads(record):
    lines = []
    for name, (fmt, bits) in KINDS.items():
        # A float is compared by its bits.
        shown = bits if name.startswith("f") else fmt
        size = struct.calcsize(fmt)
        for offset in [-(1 << 63), -size, -1, *range(len(record) + 3), (1 << 63) - 1]:
            if offset < 0:
                what = f"negative {offset} {size}"
            else:
                piece = record[offset:offset + size]
                if len(piece) < size:
                    what = f"truncated {offset} {size} {len(piece)}"
                else:
                    what = f"ok {struct.unpack(shown, piece)[0]}"
            lines.append(f"{name} {offset} {what}")
    return lines


def write_cases(rng):
    cases = []
    for name, (fmt, _) in KINDS.items():
        wide = 8 * struct.calcsize(fmt)
        cases += [(name, b) for b in (0, 1, (1 << wide) - 1, 1 << (wide - 1), (1 << (wide - 1)) - 1)]
        if name.startswith("f64"):
            cases += [(name, b) for b in special_floats()]
        if name.startswith("f32"):
            cases += [(name, b) for b in special_floats32()]
        cases += [(name, rng.getrandbits(wide)) for _ in range(100)]
    rng.shuffle(cases)
    return cases


def written(cases):
    return b"".join(struct.pack(KINDS[name][1], bits) for name, bits in cases)


# The synthetic layouts. "x" is a byte of padding, which is zero.
BAR = struct.Struct("<4sIII12i")                 # a 16-byte header, 12 fields
TRADE = struct.Struct("<qIidIIHH4x")             # time number quantity price buyer seller side marker
ARRIVAL = struct.Struct("<q")                    # time
QUOTE = struct.Struct("<qiiII")                  # time bid ask bid_quantity ask_quantity
DEPTH = struct.Struct("<qIHH" + 6 * "dIH2x")     # time sequence levels marker, 6 of price quantity orders
assert [s.size for s in (BAR, TRADE, ARRIVAL, QUOTE, DEPTH)] == [64, 40, 8, 24, 112]
MARKER = 0xA55A


def bar():
    fields = (54370, 54385, -54350, 54360, 1250, -1, 0, 2147483647, -2147483648, 17, -300, 9)
    return BAR.pack(b"BAR1", 1, 12, 20261227, *fields), fields


def trade():
    values = (1798362899700, 4012345678, 3, 5437.25, 114, 88, 1, MARKER)
    return TRADE.pack(*values), values


def fixtures():
    bar_bytes, fields = bar()
    trade_bytes, values = trade()
    lines = ["bar " + " ".join(str(n) for n in fields)]
    # Every length a bar can be cut to: the first field that is missing.
    for size in range(BAR.size):
        first = max(0, (size - 16) // 4)
        at = 16 + 4 * first
        lines.append(f"bar cut to {size}: truncated {at} 4 {max(0, size - at)}")
    lines.append(f"trade {values[1]} {struct.unpack('<Q', struct.pack('<d', values[3]))[0]}")
    for size in range(24):
        at, need = (8, 4) if size < 12 else (16, 8)
        lines.append(f"trade cut to {size}: truncated {at} {need} {max(0, size - at)}")
    return bar_bytes, trade_bytes, lines


def layouts(rng):
    """Records of the four layouts of a recorder, and the text of each: the
    values, a float by its bits. The quantities reach the limits of their
    fields, and each layout ends with a line per length it can be cut to."""
    top32, low64, top64 = (1 << 32) - 1, -(1 << 63), (1 << 63) - 1

    def price():
        return rng.choice([5437.25, 0.0, -0.0, 0.1, 1e-300, rng.uniform(-1e6, 1e6)])

    def u32():
        return rng.choice([0, 1, top32, rng.getrandbits(32)])

    def i32():
        return rng.choice([0, -1, (1 << 31) - 1, -(1 << 31), rng.randrange(-99999, 99999)])

    def time():
        return rng.choice([0, -1, low64, top64, 1798362899700 + rng.randrange(10**7)])

    def u16():
        return rng.choice([0, 1, 65535, rng.getrandbits(16)])

    made = {
        "trade": (TRADE, lambda: (time(), u32(), i32(), price(), u32(), u32(), u16(), MARKER)),
        "arrival": (ARRIVAL, lambda: (time(),)),
        "quote": (QUOTE, lambda: (time(), i32(), i32(), u32(), u32())),
        "depth": (DEPTH, lambda: (time(), u32(), 6, MARKER,
                                  *(v for _ in range(6) for v in (price(), u32(), u16())))),
    }
    files, lines = {}, []
    for name, (layout, values) in made.items():
        records = [values() for _ in range(50)]
        files[name] = b"".join(layout.pack(*r) for r in records)
        for r in records:
            lines.append(" ".join([name] + [
                str(struct.unpack("<Q", struct.pack("<d", v))[0]) if isinstance(v, float) else str(v)
                for v in r]))
        # Where each field lies: every field is aligned to its size.
        spans, at = [], 0
        for count, code in re.findall(r"(\d*)([a-zA-Z])", layout.format.lstrip("<")):
            for _ in range(int(count or 1)):
                size = struct.calcsize("<" + code)
                if code != "x":
                    spans.append((at, size))
                at += size
        for cut in range(layout.size):
            missing = [(a, n) for a, n in spans if a + n > cut]
            if missing:
                a, n = missing[0]
                lines.append(f"{name} cut to {cut}: truncated {a} {n} {max(0, cut - a)}")
            else:
                lines.append(f"{name} cut to {cut}: read")
    return files, lines


def text(lines):
    return "".join(line + "\n" for line in lines)


def main():
    if len(sys.argv) != 3 or sys.argv[1] != "gen":
        raise SystemExit(__doc__)
    work = Path(sys.argv[2])
    rng = random.Random(3267)
    record = make_record(rng)
    (work / "record.bin").write_bytes(record)
    (work / "reads.expected").write_text(text(reads(record)))
    cases = write_cases(rng)
    (work / "values.txt").write_text(text(f"{name} {bits}" for name, bits in cases))
    (work / "written.expected").write_bytes(written(cases))
    bar_bytes, trade_bytes, lines = fixtures()
    (work / "bar.bin").write_bytes(bar_bytes)
    (work / "trade.bin").write_bytes(trade_bytes)
    (work / "fixtures.expected").write_text(text(lines))
    files, lines = layouts(rng)
    for name, data in files.items():
        (work / f"{name}s.bin").write_bytes(data)
    (work / "layouts.expected").write_text(text(lines))


main()
