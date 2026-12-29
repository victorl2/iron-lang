#!/usr/bin/env python3
"""jpeg_ops.py: Jpeg of the image module against files made elsewhere (#3374).

The program is image_tool.iron, as for image_ops.py. What a file holds comes
from jpeg_reference.py, a reader and writer that shares nothing with the
library, and from jpegs/, where libjpeg-turbo said it (see its README).

  1. jpegs/: files of libjpeg-turbo with the pixels it gives for them.
  2. Pictures written by Jpeg.encode: the files are those of libjpeg-turbo,
     byte for byte (jpegs/written.txt).
  3. Generated files: gray, YCbCr, RGB, CMYK and YCCK, every pair of sampling
     factors, sequential in one scan or several, progressive with every kind
     of refinement, restart intervals, codes of up to 16 bits, numbers of up
     to 16 bits, steps of 16 bits, sizes around the widths where loops change.
  4. The orientation of the EXIF data, in both orders of bytes.
  5. Every layout, into a buffer with guard bytes; Bitmap.decode.
  6. Files that break a rule, one for each rule; files cut at every byte; a
     picture over the limits; a small file that asks for a lot of memory.
  7. Files changed at random (fixed seeds): the library and the reference
     refuse the same files and read the same pixels.

The options are those of image_ops.py.

Usage: jpeg_ops.py IRONC_BIN [--sanitize] [--valgrind] [--count=N] [--seed=N] [--flags=...]
"""
import hashlib
import os
import random
import shutil
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import jpeg_reference as jpeg  # noqa: E402
import png_reference as png  # noqa: E402
from image_checks import Tool, check, option, summary  # noqa: E402

FOLDER = os.path.join(HERE, "jpegs")
os.environ["IM_FORMAT"] = "jpeg"


def expected(data):
    try:
        width, height, layout, rows = jpeg.read(data)
    except jpeg.Bad as e:
        return f"err {e}", None
    return f"ok {width} {height} {layout}", rows


def compare(tool, data, what, under=(), op="decode"):
    line, rows = expected(data)
    got = tool.run(op, data, under)
    if rows is None:
        check(got.split("(")[0][4:] in line[4:].split("|"), f"{what}: {got}, not {line}")
        return
    check(got == line, f"{what}: {got}, not {line}")
    if got == line:
        layout = line.split()[3]
        check(tool.pixels() == png.lay_out(rows, layout, layout), f"{what}: the pixels differ")


def pattern(width, height, channels, kind):
    """The pixels of a picture that is the same everywhere."""
    seed, out = 12345, bytearray()
    for y in range(height):
        for x in range(width):
            for c in range(channels):
                seed = (seed * 1103515245 + 12345) & 0x7fffffff
                out.append((seed >> 16 & 255, x * 3 + y * 5 * (c + 1) & 255, 255 if (x // 5 + y // 7 + c) & 1 else 0,
                            255 * (seed >> 20 & 1), 128 + (x * y + c) % 9)[kind])
    return bytes(out)


def from_libjpeg(tool, under):
    with open(os.path.join(FOLDER, "pixels.txt")) as f:
        lines = [line.split() for line in f]
    check(len(lines) == len([n for n in os.listdir(FOLDER) if n.endswith(".jpg")]), "jpegs/ and pixels.txt")
    for name, width, height, layout, digest in lines:
        with open(os.path.join(FOLDER, name), "rb") as f:
            data = f.read()
        want = f"ok {width} {height} {layout}"
        got = tool.run("decode", data, under)
        check(got == want and hashlib.sha256(tool.pixels()).hexdigest() == digest, f"{name}: {got}, not {want}, or other pixels")
        line, rows = expected(data)
        check(line == want and hashlib.sha256(png.lay_out(rows, layout, layout)).hexdigest() == digest, f"{name}: the reference")
        check(tool.run("info", data) == f"{want} 1", f"{name}: info")


def written(tool, under):
    with open(os.path.join(FOLDER, "written.txt")) as f:
        lines = [line.split() for line in f]
    check(len(lines) > 100, "written.txt")
    for i, (width, height, layout, kind, quality, sampling, digest) in enumerate(lines):
        width, height, channels = int(width), int(height), 1 if layout == "Gray8" else 3
        pixels = pattern(width, height, channels, int(kind))
        settings = dict(width=width, height=height, quality=quality, sampling=sampling)
        what = f"encode {width}x{height} {layout} kind {kind} quality {quality} {sampling}"
        got = tool.run("encode", pixels, under if i % 9 == 0 else (), layout=layout, **settings)
        file = tool.pixels()
        check(got == f"ok {len(file)}" and hashlib.sha256(file).hexdigest() == digest, f"{what}: {got}, or another file")
        # The same picture in other layouts gives the same file.
        other = {1: "GrayAlpha8 Gray16 GrayAlpha16", 3: "Rgba8 Rgb16 Rgba16"}[channels].split()[i % 3]
        rows = [[tuple(257 * v for v in pixels[at:at + channels])] for at in range(0, len(pixels), channels)]
        tool.run("encode", png.lay_out(rows, layout, other), layout=other, **settings)
        check(tool.pixels() == file, f"{what} from {other}: another file")
        if i % 7 == 0:
            compare(tool, file, what)


FACTORS = [(h, v) for h in range(1, 5) for v in range(1, 5)]


def numbers(rng, how):
    """The numbers of a block in the order of the zigzag."""
    block = [0] * 64
    if how == "dc":
        block[0] = rng.randint(-200, 200)
        return block
    for k in range(64):
        if k == 0 or rng.random() < (0.9 if how == "full" else 0.4 / (1 + k / 6)):
            top = rng.choice([1, 1, 2, 5, 60, 1023]) if how != "huge" else rng.choice([1, 700, 5000, 32767])
            block[k] = rng.randint(-top, top) if k else rng.randint(-600, 600)
    if how == "last":
        block[63] = rng.choice([-1, 1, 7])
    return block


def progression(rng, count):
    """The scans of a progressive file, in an order that is allowed."""
    low = rng.choice([0, 0, 1, 2])
    parts = list(range(count))
    if rng.random() < 0.7 or count == 1:
        first = [(parts, 0, 0, 0, low)]
    else:
        first = [([p], 0, 0, 0, low) for p in parts]
    later = [[(parts if rng.random() < 0.5 or count == 1 else [p], 0, 0, bit + 1, bit)] for bit in range(low - 1, -1, -1) for p in parts]
    # (a scan of all parts does it for each of them)
    lines, done = [], set()
    for scans in later:
        chosen, _, _, high, _ = scans[0]
        chosen = [p for p in chosen if (p, high) not in done]
        done |= {(p, high) for p in chosen}
        if chosen:
            lines.append([(chosen, *scans[0][1:])])
    for p in parts:
        at = 1
        while at < 64:
            end = min(63, at + rng.choice([0, 4, 9, 30, 62]))
            bit = rng.choice([0, 0, 1, 2, 3])
            lines.append([([p], at, end, 0, bit)] + [([p], at, end, b + 1, b) for b in range(bit - 1, -1, -1)])
            at = end + 1
    out = []
    refine = [line for line in lines if line[0][1] == 0]
    out += [scan for line in refine for scan in line]
    lines = [line for line in lines if line[0][1] > 0]
    while lines:
        line = rng.choice(lines)
        out.append(line.pop(0))
        if not line:
            lines.remove(line)
    return first + out


def generated(rng, width=None, height=None, factors=None, how=None):
    width, height = width or rng.randint(1, 40), height or rng.randint(1, 40)
    count = 3 if factors else rng.choice([1, 3, 3, 3, 4])
    if not factors:
        factors = [rng.choice(FACTORS) for _ in range(count)]
        if rng.random() < 0.6:
            factors = [rng.choice([(1, 1), (2, 1), (1, 2), (2, 2)])] + [(1, 1)] * (count - 1)
    hs, vs = (1, 1) if count == 1 else (max(h for h, _ in factors), max(v for _, v in factors))
    columns, rows = -(-width // (8 * hs)), -(-height // (8 * vs))
    how = how or rng.choice(["dc", "few", "few", "full", "last", "huge"])
    progressive = rng.random() < 0.5
    parts = []
    for i, (h, v) in enumerate(factors):
        n = columns * rows * (h * v if count > 1 else 1)
        parts.append(((1, 2, 3, 4)[i], h, v, min(1, i), [numbers(rng, how) for _ in range(n)]))
    if count == 3 and rng.random() < 0.15:
        parts = [(b"RGB"[i], *p[1:]) for i, p in enumerate(parts)]
    wide = rng.random() < 0.1
    quant = {t: [rng.randint(1, rng.choice([1, 8, 65535 if wide else 255])) for _ in range(64)] for t in (0, 1)}
    if progressive:
        scans = progression(rng, count)
        if sum(h * v for h, v in factors) > 10:
            scans = [([p], *scan[1:]) for scan in scans for p in scan[0]]
    elif sum(h * v for h, v in factors) > 10 or rng.random() < 0.25:
        order = list(range(count))
        rng.shuffle(order)
        scans = [([p], 0, 63, 0, 0) for p in order]
    else:
        scans = [(list(range(count)), 0, 63, 0, 0)]
    ahead = b""
    if rng.random() < 0.3:
        ahead += jpeg.segment(0xe0, b"JFIF\0\1\1\0\0\1\0\1\0\0")
    if rng.random() < 0.3:
        ahead += jpeg.segment(0xee, b"Adobe\0\x64\0\0\0\0" + bytes([rng.choice([0, 1, 2])]))
    if rng.random() < 0.2:
        ahead += jpeg.segment(0xfe, b"a comment \xff\xd9\xff\xc0")
    weigh = rng.choice([None, None, lambda s, n: 1, lambda s, n: 3 ** (s % 23)])
    return jpeg.write(width, height, parts, quant, scans, progressive, rng.choice([0, 0, 1, 2, 7]), ahead, weigh, wide)


def kinds(tool, rng, under):
    files = []
    for h, v in FACTORS:
        files.append((generated(rng, 37, 35, [(h, v), (1, 1), (1, 1)], "few"), f"{h}x{v}"))
        files.append((generated(rng, 21, 50, [(h, v), rng.choice(FACTORS), (2, 2)], "few"), f"{h}x{v} mixed"))
    for width in (1, 2, 3, 4, 5, 15, 16, 17, 31, 32, 33, 34, 35, 65, 100):
        for factors in ([(1, 1)] * 3, [(2, 1), (1, 1), (1, 1)], [(1, 2), (1, 1), (1, 1)], [(2, 2), (1, 1), (1, 1)]):
            files.append((generated(rng, width, rng.choice([1, 2, 9, 17, 33]), factors), f"width {width} {factors[0]}"))
    files += [(generated(rng, how="huge"), "numbers of up to 16 bits") for _ in range(60)]
    for i, (data, what) in enumerate(files):
        check(expected(data)[1] is not None, f"{what}: the reference refuses its file: {expected(data)[0]}")
        compare(tool, data, what, under if i % 8 == 0 else (), "any" if i % 2 else "decode")


def exif(order, value, kind=3, count=1, tag=0x0112):
    end = {"II": "<", "MM": ">"}[order]
    entry = struct.pack(end + "HHI", tag, kind, count) + struct.pack(end + "HH", value, 0)
    other = struct.pack(end + "HHII", 0x0100, 4, 1, 7)
    return jpeg.segment(0xe1, b"Exif\0\0" + order.encode() + struct.pack(end + "HIH", 42, 8, 2) + other + entry + bytes(4))


def orientation(tool, rng):
    data = generated(rng, 9, 9)
    line = expected(data)[0]
    for order in ("II", "MM"):
        cases = [(exif(order, v), v) for v in range(1, 9)]
        cases += [(exif(order, 0), 1), (exif(order, 9), 1), (exif(order, 6, 4), 1), (exif(order, 6, tag=0x0113), 1)]
        whole = exif(order, 6)
        cases += [(jpeg.segment(0xe1, whole[4:4 + n]), 6 if n >= len(whole) - 6 else None) for n in range(len(whole) - 4)]
        for segment, want in cases:
            got = tool.run("info", data[:2] + segment + data[2:])
            check(got == f"{line} {want}" or want is None and got in (f"{line} 1", f"{line} 6"), f"EXIF {order} {segment.hex()}: {got}, not {want}")


def layouts(tool, rng):
    for factors in ([(1, 1)], [(2, 2), (1, 1), (1, 1)], [(1, 1)] * 4):
        parts = [(i + 1, h, v, 0, [numbers(rng, "few") for _ in range(12 * h * v)]) for i, (h, v) in enumerate(factors)]
        data = jpeg.write(20 * factors[0][0], 30, parts, {0: [7] * 64}, [(list(range(len(parts))), 0, 63, 0, 0)])
        line, rows = expected(data)
        for layout in png.LAYOUTS:
            what = f"{len(parts)} colours as {layout}"
            check(tool.run("as", data, layout=layout) == " ".join(line.split()[:3] + [layout]), what)
            check(tool.pixels() == png.lay_out(rows, line.split()[3], layout), f"{what}: the pixels differ")


def rules(tool, rng):
    block = [5, 3, 0, 1] + [0] * 60
    three = [(i, 1, 1, 0, [block, block]) for i in (1, 2, 3)]
    whole = [([0, 1, 2], 0, 63, 0, 0)]
    steps = {0: [4] * 64}

    def make(parts=three, scans=whole, **more):
        return jpeg.write(16, 8, parts, more.pop("quant", steps), scans, **more)

    def without(data, kind):
        at = data.index(bytes([255, kind]))
        return data[:at] + data[at + 2 + jpeg.u16(data, at + 2):]

    def changed(data, kind, at, value, skip=0):
        place = -1
        for _ in range(skip + 1):
            place = data.index(bytes([255, kind]), place + 1)
        return data[:place + at] + bytes([value]) + data[place + at + 1:]
    good = make()
    gray = make([(1, 1, 1, 0, [block, block])], [([0], 0, 63, 0, 0)])
    several = [([p], 0, 63, 0, 0) for p in (0, 1, 2)]
    dc, ac = ([0, 1, 2], 0, 0, 0, 0), [([p], 1, 63, 0, 0) for p in (0, 1, 2)]
    restart = make([(1, 1, 1, 0, [block, block])], [([0], 0, 63, 0, 0)], interval=1)
    sos = good.index(b"\xff\xda")
    ok, okg, corrupt, cut, unsupported = "ok 16 8 Rgb8", "ok 16 8 Gray8", "err Corrupt", "err Truncated", "err Unsupported"
    cases = {
        "good": (good, ok), "gray": (gray, okg), "nothing": (b"", cut), "a PNG": (png.SIGNATURE, "err NotThisFormat"),
        "only the start": (b"\xff\xd8", cut), "after the start": (b"\xff\xd8\0\0", "err NotThisFormat"),
        "after the end": (good + b"more", ok), "no end": (good[:-2], cut), "half an end": (good[:-1], cut),
        "no pixels": (good[:sos] + b"\xff\xd9", corrupt), "no size": (without(good, 0xc0), corrupt),
        "two sizes": (good[:2] + good[good.index(b"\xff\xc0"):good.index(b"\xff\xc4")] + good[2:], corrupt),
        "the pixels twice": (good[:-2] + good[sos:], corrupt),
        "two starts": (b"\xff\xd8" + good, corrupt), "extended": (make(sof=0xc1), ok),
        "lossless": (make(sof=0xc3), unsupported), "hierarchical": (make(sof=0xc5), unsupported),
        "arithmetic": (make(sof=0xc9), unsupported), "progressive arithmetic": (make(sof=0xca), unsupported),
        "marker C8": (make(sof=0xc8), corrupt), "height later": (good[:2] + jpeg.segment(0xdc, b"\0\1") + good[2:], unsupported),
        "12 bits": (changed(good, 0xc0, 4, 12), unsupported), "9 bits": (changed(good, 0xc0, 4, 9), corrupt),
        "width 0": (changed(good, 0xc0, 8, 0), corrupt), "height 0": (changed(good, 0xc0, 6, 0), unsupported),
        "length of the size": (changed(good, 0xc0, 3, 16), corrupt), "four colours in three": (changed(good, 0xc0, 9, 4), corrupt),
        "no colours": (good[:2] + jpeg.segment(0xc0, bytes([8, 0, 8, 0, 16, 0])) + good[2:], corrupt),
        "two colours": (make(three[:2], [([0, 1], 0, 63, 0, 0)]), unsupported),
        "five colours": (good[:2] + jpeg.segment(0xc0, bytes([8, 0, 8, 0, 16, 5] + [1, 17, 0] * 5)) + good[2:], unsupported),
        "the same name": (changed(good, 0xc0, 13, 1), corrupt), "factor 0": (changed(good, 0xc0, 11, 0x01), corrupt),
        "factor 5": (changed(good, 0xc0, 11, 0x15), corrupt), "table 4": (changed(good, 0xc0, 12, 4), corrupt),
        "factor 0 of gray": (changed(gray, 0xc0, 11, 0x10), corrupt), "factors of gray": (changed(gray, 0xc0, 11, 0x42), okg),
        "no steps": (without(good, 0xdb), corrupt), "a step of 0": (changed(good, 0xdb, 20, 0), corrupt),
        "steps 4": (changed(good, 0xdb, 4, 4), corrupt), "steps of 24 bits": (changed(good, 0xdb, 4, 0x20), corrupt),
        "63 steps": (good[:2] + jpeg.segment(0xdb, bytes([1] + [1] * 63)) + good[2:], corrupt),
        "steps of 16 bits": (make(wide=True), ok), "steps after the first scan": (
            make(scans=several)[:2] + jpeg.segment(0xdb, bytes([0] + [9] * 64)) + make(scans=several)[2:], ok),
        "no codes": (without(good, 0xc4), corrupt), "codes 4": (changed(good, 0xc4, 4, 4), corrupt),
        "codes of kind 2": (changed(good, 0xc4, 4, 0x20), corrupt), "too many codes": (changed(good, 0xc4, 5, 3), corrupt),
        "codes that do not fit": (good[:2] + jpeg.segment(0xc4, bytes([0, 3] + [0] * 15 + [1, 2, 3])) + good[2:], corrupt),
        "fewer symbols than codes": (good[:2] + jpeg.segment(0xc4, bytes([0, 2] + [0] * 15 + [1])) + good[2:], corrupt),
        "a first number of 16 bits": (good[:2] + jpeg.segment(0xc4, bytes([0, 1] + [0] * 15 + [16])) + good[2:], corrupt),
        "a code of ones": (good[:2] + jpeg.segment(0xc4, bytes([3, 2] + [0] * 15 + [1, 2])) + good[2:], ok),
        "interval of 1 byte": (good[:2] + jpeg.segment(0xdd, b"\1") + good[2:], corrupt),
        "restart": (restart, okg), "another restart": (restart.replace(b"\xff\xd0", b"\xff\xd3"), corrupt),
        "no restart": (gray[:2] + jpeg.segment(0xdd, b"\0\1") + gray[2:], corrupt),
        "bytes before a restart": (restart.replace(b"\xff\xd0", b"abc\xff\xd0"), okg),
        "fill bytes": (good.replace(b"\xff\xda", b"\xff\xff\xff\xda"), ok), "a lonely restart": (good[:2] + b"\xff\xd1" + good[2:], ok),
        "no marker": (good[:sos] + b"x" + good[sos:], corrupt), "marker 02": (good[:2] + b"\xff\2\0\2" + good[2:], corrupt),
        "a length of 1": (good[:2] + b"\xff\xe5\0\1" + good[2:], corrupt), "a long segment": (good[:2] + b"\xff\xe5\xff\xff" + good[2:], cut),
        "no colours in a scan": (changed(good, 0xda, 4, 0), corrupt), "length of a scan": (changed(good, 0xda, 4, 2), corrupt),
        "unknown colour": (changed(good, 0xda, 5, 9), corrupt), "a colour twice": (changed(good, 0xda, 7, 1), corrupt),
        "codes 5 of a scan": (changed(good, 0xda, 6, 0x50), corrupt), "unknown codes": (changed(good, 0xda, 6, 0x22), corrupt),
        "numbers that a sequential scan says": (changed(good, 0xda, 12, 9), ok),
        "several scans": (make(scans=several), ok), "a scan is missing": (make(scans=several[:2]), corrupt),
        "a scan twice": (make(scans=several + several[:1]), corrupt), "colours in another order": (make(scans=several[::-1]), ok),
        "more than ten blocks": (jpeg.write(16, 8, [(i, 2, 2, 0, [block] * 4) for i in (1, 2, 3)], steps, whole), corrupt),
        "progressive": (make(scans=[dc] + ac, progressive=True), ok), "only the first numbers": (make(scans=[dc], progressive=True), ok),
        "the others first": (make(scans=ac + [dc], progressive=True), corrupt),
        "all numbers in one": (make(scans=whole, progressive=True), corrupt),
        "two colours of the others": (make(scans=[dc, ([0, 1], 1, 63, 0, 0)], progressive=True), corrupt),
        "a refinement first": (make(scans=[([0, 1, 2], 0, 0, 1, 0)], progressive=True), corrupt),
        "a refinement twice": (make(scans=[([0, 1, 2], 0, 0, 0, 1), ([0, 1, 2], 0, 0, 1, 0), ([0, 1, 2], 0, 0, 1, 0)], progressive=True), corrupt),
        "a refinement of two bits": (make(scans=[([0, 1, 2], 0, 0, 0, 2), ([0, 1, 2], 0, 0, 2, 0)], progressive=True), corrupt),
        "numbers 5 to 64": (changed(make(scans=[dc] + ac, progressive=True), 0xda, 8, 64, 1), corrupt),
        "a shift of 14": (changed(make(scans=[dc], progressive=True), 0xda, 13, 14), corrupt),
        "over the limits": (jpeg.write(20000, 20000, [(1, 1, 1, 0, [])], steps, []), corrupt),
    }
    for name, (data, want) in cases.items():
        got = tool.run("decode", data)
        check(got == want or got.split("(")[0] == want, f"{name}: {got}, not {want}")
        said = expected(data)[0] if name != "over the limits" else want
        check(want.split()[1] in said and want[:3] == said[:3], f"{name}: the reference says {said}, not {want}")
    # The codes are 00 for the end of a block, 01 for a number and 10 for 15
    # zeros and a number. Three times 10 leaves 14 places, the fourth is too
    # much, whether the block is said to be over behind it or not.
    head = good[:2] + jpeg.segment(0xdb, bytes([0] + [1] * 64)) + jpeg.segment(0xc0, bytes([8, 0, 8, 0, 8, 1, 1, 17, 0]))
    head += jpeg.segment(0xc4, bytes([0, 1] + [0] * 15 + [0])) + jpeg.segment(0xc4, bytes([16, 0, 3] + [0] * 14 + [0, 1, 0xf1]))
    head += jpeg.segment(0xda, bytes([1, 1, 0, 0, 63, 0]))
    for number in ("", "011"):
        for runs, want in ((3, "ok 8 8 Gray8"), (4, corrupt)):
            for end in ("00", ""):
                bits = "0" + number + "101" * runs + end
                bits += "1" * (-len(bits) % 8) + ("" if end else "1" * 32)
                data = head + int(bits, 2).to_bytes(len(bits) // 8, "big").replace(b"\xff", b"\xff\0") + b"\xff\xd9"
                got = tool.run("decode", data)
                name = f"{runs} runs of 15 after '{number}', then '{end}'"
                check(got.split("(")[0] == (want if end else corrupt), f"{name}: {got}")
                check(expected(data)[0].split("|")[0] in (want if end else corrupt, "err Truncated"), f"{name}: the reference")
    # A picture of 400 million pixels, and 100 million in a few bytes.
    large = changed(changed(changed(changed(gray, 0xc0, 5, 78), 0xc0, 6, 32), 0xc0, 7, 78), 0xc0, 8, 32)
    check(tool.run("decode", large) == "err TooLarge(20000, 20000)", "a picture over the limits")
    small = changed(changed(changed(changed(gray, 0xc0, 5, 39), 0xc0, 6, 16), 0xc0, 7, 39), 0xc0, 8, 16)
    check(tool.run("decode", small) == cut, "a lot of memory")
    for name, data in (("one scan", good), ("restarts", restart), ("progressive", make(scans=[dc] + ac, progressive=True))):
        sweep(tool, [data[:n] for n in range(len(data))], f"{name} cut")


def sweep(tool, files, what, exact=True):
    got = tool.run("sweep", b"".join(b"%d\n" % len(f) + f for f in files)).split("\n")
    check(len(got) == len(files), f"{what}: {len(got)} answers for {len(files)} files: {got[-1]}")
    good = 0
    for i, (line, data) in enumerate(zip(got, files)):
        line = line.split(" ", 1)[1].split("(")[0]
        if line == "err TooLarge":
            continue
        want, rows = expected(data)
        if rows is None:
            # Which of two faults is met first is not the same in both.
            kinds = want[4:].split("|") if exact else ["Truncated", "Corrupt", "Unsupported", "NotThisFormat"]
            check(line[4:] in kinds, f"{what} {i}: {line}, not {want}: {data.hex()[:3000]}")
            continue
        width, height, layout = want.split()[1:]
        h = 14695981039346656037
        for b in png.lay_out(rows, layout, "Rgba16"):
            h = (h ^ b) * 1099511628211 & 0xffffffffffffffff
        good += 1
        check(line == f"ok {width} {height} Rgba16 {h}", f"{what} {i}: {line}, not {want}: {data.hex()[:3000]}")
    return good


def changed_files(tool, count, seed):
    rng = random.Random(seed)
    files, good = [], 0
    for i in range(count):
        data = bytearray(generated(rng, rng.randint(1, 24), rng.randint(1, 20)))
        scan = data.index(b"\xff\xda")
        for _ in range(rng.choice([0, 1, 1, 1, 2, 4])):
            # Half of the changes are in the headers.
            at = rng.randrange(2, scan + 12) if rng.random() < 0.5 else rng.randrange(min(scan, len(data) - 1), len(data))
            at = min(at, len(data) - 1)
            how = rng.random()
            if how < 0.6:
                data[at] ^= 1 << rng.randrange(8)
            elif how < 0.8:
                data[at] = rng.choice([0, 1, 255, 5, 128])
            elif how < 0.9:
                del data[at:at + rng.randint(1, 4)]
            else:
                data[at:at] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 4)))
        # (the reference would need long for a picture of many blocks)
        at = max(data.find(b"\xff\xc0"), data.find(b"\xff\xc2"))
        if at >= 0 and at + 9 < len(data) and jpeg.u16(data, at + 5) * jpeg.u16(data, at + 7) > 20000:
            data[at + 5] = data[at + 7] = 0
        files.append(bytes(data))
        if len(files) == 250 or i == count - 1:
            good += sweep(tool, files, f"changed (seed {seed}) {i - len(files) + 1} +", False)
            files = []
    return good


def main():
    scratch = tempfile.mkdtemp(prefix="jpeg_ops_")
    try:
        tool = Tool(sys.argv[1], scratch)
        under = ()
        if "--valgrind" in sys.argv and shutil.which("valgrind"):
            under = ("valgrind", "-q", "--error-exitcode=9", "--leak-check=full", "--errors-for-leak-kinds=definite,indirect")
        rng = random.Random(3374)
        from_libjpeg(tool, under)
        written(tool, under)
        kinds(tool, rng, under)
        orientation(tool, rng)
        layouts(tool, rng)
        rules(tool, rng)
        count, seed = int(option("count", "1500")), int(option("seed", "1"))
        good = changed_files(tool, count, seed)
        print(f"{count} changed files, {good} of them still pictures")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    summary("jpeg_ops")


main()
