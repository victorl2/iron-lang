#!/usr/bin/env python3
"""The independent side of the `binary` module's test (#3267): records that
Python's struct packs, and what a correct reader and writer make of them.

  reference.py gen DIR      writes record.bin, values.txt, bar.bin, trade.bin
                            and, computed from them with struct alone,
                            reads.expected, written.expected, fixtures.expected
                            and trade_written.expected

Nothing here is market data: every value is made up.
"""
import random
import struct
import sys
from pathlib import Path

# name -> (struct format of the number, struct format of its bits)
KINDS = {
    "i32_le": ("<i", None),
    "u32_le": ("<I", None),
    "f64_le": ("<d", "<Q"),
}
WRITERS = ["f64_le"]


def special_floats():
    """Bit patterns a conversion would change: both zeros, the infinities,
    quiet and signalling NaNs with a payload, the ends of each range."""
    return [0, 1 << 63, 0x7FF0000000000000, 0xFFF0000000000000,
            0x7FF8000000000001, 0xFFF8DEADBEEF1234, 0x7FF0000000000001,
            1, 0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF,
            struct.unpack("<Q", struct.pack("<d", 5437.25))[0],
            struct.unpack("<Q", struct.pack("<d", -0.1))[0]]


def make_record(rng):
    """Bytes with the edges of every width at every alignment."""
    out = bytearray()
    for bits in special_floats():
        out += struct.pack("<Q", bits)
        out += bytes(rng.randrange(256) for _ in range(rng.randrange(1, 4)))
    for n in (-(1 << 31), (1 << 31) - 1, -1, 0, 1, -559038737):
        out += struct.pack("<i", n) + bytes([rng.randrange(256)])
    out += bytes(rng.randrange(256) for _ in range(120))
    return bytes(out)


def reads(record):
    lines = []
    for name, (fmt, bits) in KINDS.items():
        size = struct.calcsize(fmt)
        for offset in [-(1 << 63), -size, -1, *range(len(record) + 3), (1 << 63) - 1]:
            if offset < 0:
                what = f"negative {offset} {size}"
            else:
                piece = record[offset:offset + size]
                if len(piece) < size:
                    what = f"truncated {offset} {size} {len(piece)}"
                else:
                    what = f"ok {struct.unpack(bits or fmt, piece)[0]}"
            lines.append(f"{name} {offset} {what}")
    return lines


def write_cases(rng):
    cases = []
    for name in WRITERS:
        fmt, bits_fmt = KINDS[name]
        wide = 8 * struct.calcsize(fmt)
        cases += [(name, b) for b in special_floats()]
        cases += [(name, rng.getrandbits(wide)) for _ in range(200)]
    rng.shuffle(cases)
    return cases


def written(cases):
    return b"".join(struct.pack(KINDS[name][1], bits) for name, bits in cases)


# The synthetic layouts.
BAR = struct.Struct("<4sIII12i")                 # a 16-byte header, 12 fields
TRADE = struct.Struct("<qIidIIBB6x")             # 40 bytes, 6 of them padding
assert BAR.size == 64 and TRADE.size == 40


def bar():
    fields = (54370, 54385, -54350, 54360, 1250, -1, 0, 2147483647, -2147483648, 17, -300, 9)
    return BAR.pack(b"BAR1", 1, 12, 20261227, *fields), fields


def trade():
    values = (1798362899700, 4012345678, 3, 5437.25, 114, 88, 1, 0xA5)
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


main()
