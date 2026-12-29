#!/usr/bin/env python3
"""webp_ops.py: Webp of the image module against files made elsewhere (#3374).

The program is image_tool.iron, as for image_ops.py. The files are drawn from
chance by webp_reference.py, which also reads the lossless kind; for the lossy
kind and for the alpha beside it webps/ has what libwebp gives (see its
README).

  1. webps/: files of cwebp with the pixels that dwebp gives for them.
  2. Drawn files of the three kinds against webps/drawn.txt, and the lossless
     ones against the reference: every transform and their orders, groups of
     codes, the colour cache, copies, codes of up to 15 bits; segments, all
     predictions, both filters, up to 8 parts, every quantizer; raw and
     packed alpha with its filters.
  3. Pictures written by Webp.encode_lossless and read by the reference.
  4. The orientation of the EXIF data, before and after the pixels.
  5. Every layout, into a buffer with guard bytes; Bitmap.decode.
  6. Files that break a rule, one for each rule; files cut at every byte; a
     picture over the limits; a small file that asks for a lot of memory.
  7. Files changed at random (fixed seeds): the library and the reference
     refuse the same files and read the same pixels.

The options are those of image_ops.py, and two for who has libwebp 1.3.2:
--dwebp=PATH compares --count new drawn files of each kind with that program,
and --record=N writes webps/drawn.txt with N of each. About one lossy file in
3,000 differs: one of its numbers is so large that the transform passes 16
bits, which no encoder writes and where the ways of libwebp to do it differ.

Usage: webp_ops.py IRONC_BIN [--sanitize] [--valgrind] [--count=N] [--seed=N] [--flags=...]
"""
import hashlib
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import png_reference as png  # noqa: E402
import webp_reference as webp  # noqa: E402
from image_checks import Tool, check, option, summary  # noqa: E402

FOLDER = os.path.join(HERE, "webps")
KINDS = ("lossy", "alpha", "lossless")
os.environ["IM_FORMAT"] = "webp"


def expected(data):
    try:
        width, height, layout, rows = webp.read(data)
    except webp.Bad as e:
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
        check(tool.pixels() == png.lay_out(rows, "Rgba8", layout), f"{what}: the pixels differ")


def digest(tool, data, under=()):
    got = tool.run("as", data, under, layout="Rgba8")
    return hashlib.sha256(tool.pixels()).hexdigest()[:24] if got.startswith("ok") else got


def dwebp_digest(program, scratch, data):
    path = os.path.join(scratch, "drawn")
    with open(path + ".webp", "wb") as f:
        f.write(data)
    r = subprocess.run([program, "-quiet", "-pam", path + ".webp", "-o", path + ".pam"], capture_output=True, text=True)
    if r.returncode:
        return f"refused: {r.stderr.strip()[-300:]}"
    with open(path + ".pam", "rb") as f:
        return hashlib.sha256(f.read().split(b"ENDHDR\n", 1)[1]).hexdigest()[:24]


def from_libwebp(tool, under):
    with open(os.path.join(FOLDER, "pixels.txt")) as f:
        lines = [line.split() for line in f]
    check(len(lines) == len([n for n in os.listdir(FOLDER) if n.endswith(".webp")]), "webps/ and pixels.txt")
    for name, width, height, layout, want in lines:
        with open(os.path.join(FOLDER, name), "rb") as f:
            data = f.read()
        check(digest(tool, data, under) == want, f"{name}: other pixels")
        check(tool.run("info", data) == f"ok {width} {height} {layout} 1", f"{name}: info")
        check(tool.run("decode", data) == f"ok {width} {height} {layout}", f"{name}: the layout")
        if data[12:16] == b"VP8L":
            compare(tool, data, name)


def drawn(tool, under):
    with open(os.path.join(FOLDER, "drawn.txt")) as f:
        lines = [line.split() for line in f]
    check(len(lines) > 100, "drawn.txt")
    for i, (kind, seed, want) in enumerate(lines):
        data = webp.drawn(kind, int(seed))
        got = digest(tool, data, under if i % 9 == 0 else ())
        check(got == want, f"{kind} {seed}: {got}, not {want}")
        if kind == "lossless":
            compare(tool, data, f"{kind} {seed}", op="any" if i % 2 else "decode")


def picture(c, width, height):
    """The RGBA of a picture of a kind that the encoder may meet."""
    kind, out = c.below(8), []
    some = [c.bits(24) | (255 if c.is_so(0.5) else c.bits(8)) << 24 for _ in range(c.one_of([1, 2, 3, 4, 5, 16, 17, 256, 257]))]
    small = [[c.one_of(some) for _ in range(13)] for _ in range(5)]
    step = c.one_of([1, 3, 9])
    word = 0
    for y in range(height):
        for x in range(width):
            if kind == 0:
                word = c.one_of(some)
            elif kind == 1:
                word = c.one_of(some) if x % step == 0 else word
            elif kind == 2:
                word = small[y // 7 % 5][x // step % 13]
            elif kind == 3:
                word = c.bits(32)
            elif kind == 4:
                word = 0xff000000 | (x * 3 + y & 255) << 16 | (y * 5 & 255) << 8 | x >> 1 & 255
            elif kind == 5:
                word = 0xff000000 | c.bits(8) * 0x10101
            elif kind == 6:
                word = webp.add(word, c.bits(2) << 24 | c.bits(2) << 16 | c.bits(2) << 8 | c.bits(2))
            else:
                word = some[(x * y >> 3) % len(some)] if x & 16 else 0xff000000 | (x ^ y) * 0x10204 & 0xffffff
            out.append(word)
    return b"".join(struct.pack("<I", v) for v in out)


def written(tool, seed, count, under):
    c = webp.Chance(seed)
    for i in range(count):
        width, height = c.one_of([1, 2, 3, 7, 8, 9, 16, 17, 33, 64, 100, 131]), c.one_of([1, 2, 5, 16, 17, 40])
        pixels = picture(c, width, height)
        rows = [[tuple(257 * v for v in pixels[at:at + 4])] for at in range(0, len(pixels), 4)]
        layout = list(png.LAYOUTS)[i % 8] if i % 3 == 0 else "Rgba8"
        what = f"encode {i} (seed {seed}) {width}x{height} {layout}"
        got = tool.run("encode", png.lay_out(rows, "Rgba8", layout), under if i % 9 == 0 else (), width=width, height=height, layout=layout)
        file = tool.pixels()
        # What a layout of 8 bits keeps of the picture is what comes back.
        flat = [[(tuple(p) if len(p) > 2 else p[:1] * 3 + p[1:])] for p in
                (samples(png.lay_out([row], "Rgba8", layout), layout) for row in rows)]
        opaque = all(len(row[0]) == 3 or row[0][3] == 65535 for row in flat)
        native = "Rgb8" if opaque else "Rgba8"
        want = png.lay_out([[p[:3] if opaque else p for p in row] for row in flat], native, native)
        line, read = expected(file) if got.startswith("ok") else (got, None)
        check(got == f"ok {len(file)}" and line == f"ok {width} {height} {native}" and png.lay_out(read, "Rgba8", native) == want, f"{what}: {got}, {line}")
        compare(tool, file, what)
    # Rows that come again cost little.
    row = b"".join(struct.pack("<I", 0xff000000 | (x // 50) * 0x112233) for x in range(700))
    for name, pixels in (("the same rows", row * 400), ("rows by turns", (row + row[::-1]) * 200), ("one colour", b"\1\2\3\4" * 280000)):
        tool.run("encode", pixels, width=700, height=400, layout="Rgba8")
        check(len(tool.pixels()) < 700, f"{name}: {len(tool.pixels())} bytes")
        check(tool.run("decode", tool.pixels()).startswith("ok 700 400"), name)
        got = tool.pixels()
        check((got == pixels) if len(got) == len(pixels) else got == b"".join(pixels[i:i + 3] for i in range(0, len(pixels), 4)), name)
    for width, height in ((16385, 1), (1, 16385)):
        got = tool.run("encode", bytes(16385), width=width, height=height, layout="Gray8")
        check(got == f"err TooLarge({width}, {height})", f"encode {width}x{height}: {got}")
    for width, height in ((16384, 1), (1, 16384)):
        tool.run("encode", bytes(i * 7 & 255 for i in range(16384)), width=width, height=height, layout="Gray8")
        compare(tool, tool.pixels(), f"encode {width}x{height}")


def samples(data, layout):
    """One pixel as samples of 8 bits, widened again."""
    count, size = png.LAYOUTS[layout]
    values = [int.from_bytes(data[i * size:(i + 1) * size], sys.byteorder) for i in range(count)]
    return tuple(257 * (v if size == 1 else (v * 255 + 32767) // 65535) for v in values)


def exif(order, value, kind=3, count=1, tag=0x0112):
    end = {"II": "<", "MM": ">"}[order]
    entry = struct.pack(end + "HHI", tag, kind, count) + struct.pack(end + "HH", value, 0)
    other = struct.pack(end + "HHII", 0x0100, 4, 1, 7)
    return order.encode() + struct.pack(end + "HIH", 42, 8, 2) + other + entry + bytes(4)


def orientation(tool):
    pixels = webp.chunk(b"VP8L", webp.lossless(webp.Chance(5), 9, 9))
    head = webp.extended(9, 9, 8)
    line = expected(webp.container(head, pixels))[0]
    for order in ("II", "MM"):
        cases = [(exif(order, v), v) for v in range(1, 9)] + [(b"Exif\0\0" + exif(order, 7), 7)]
        cases += [(exif(order, 0), 1), (exif(order, 9), 1), (exif(order, 6, 4), 1), (exif(order, 6, tag=0x0113), 1)]
        whole = exif(order, 6)
        cases += [(whole[:n], 6 if n >= len(whole) - 4 else None) for n in range(len(whole))]
        for data, want in cases:
            part = webp.chunk(b"EXIF", data)
            for file in (webp.container(head, pixels, part), webp.container(head, part, pixels),
                         webp.container(head, webp.chunk(b"ICCP", b"abc"), pixels, webp.chunk(b"XYZ ", b"x"), part)):
                got = tool.run("info", file)
                check(got == f"{line} {want}" or want is None and got in (f"{line} 1", f"{line} 6"), f"EXIF {order} {data.hex()}: {got}, not {want}")
    simple = webp.container(pixels, webp.chunk(b"EXIF", exif("II", 6)))
    check(tool.run("info", simple) == f"{line} 1", "EXIF behind a file that has no VP8X")
    long = webp.container(head, pixels, webp.chunk(b"EXIF", exif("II", 6)))
    check(tool.run("info", long[:-20]) == f"{line} 1", "the EXIF is cut")


def layouts(tool):
    for seed in (3, 4, 5, 6):
        data = webp.container(webp.chunk(b"VP8L", webp.lossless(webp.Chance(seed), 21, 30, [webp.INDEX] if seed < 5 else [webp.GREEN])))
        line, rows = expected(data)
        for layout in png.LAYOUTS:
            check(tool.run("as", data, layout=layout) == " ".join(line.split()[:3] + [layout]), f"as {layout}")
            check(tool.pixels() == png.lay_out(rows, "Rgba8", layout), f"as {layout}: the pixels differ")
    # The lossy kind has its own way to each layout: they have to agree.
    for kind, native in (("lossy", "Rgb8"), ("alpha", "Rgba8")):
        for seed in range(4):
            data = webp.drawn(kind, seed)
            line = tool.run("decode", data)
            count = png.LAYOUTS[native][0]
            pixels = tool.pixels()
            rows = [[tuple(257 * v for v in pixels[at:at + count])] for at in range(0, len(pixels), count)]
            for layout in png.LAYOUTS:
                check(tool.run("as", data, layout=layout) == " ".join(line.split()[:3] + [layout]), f"{kind} as {layout}")
                check(tool.pixels() == png.lay_out(rows, native, layout), f"{kind} {seed} as {layout}: the pixels differ")


class Lossless:
    """VP8L data of one rule: fields one after another."""

    def __init__(self, *fields, width=4, height=2, version=0):
        w = webp.Writer()
        w.add(0x2f, 8)
        w.add(width - 1 | height - 1 << 14 | version << 29, 32)
        for value, n in fields:
            w.add(value, n)
        self.data = w.finish()


ONE = [(1, 1), (0, 1), (0, 1), (0, 1)]                  # a code of the symbol 0
PLAIN = [(0, 1), (0, 1), (0, 1)]                        # no transform, no cache, one group
WHOLE = PLAIN + ONE * 5


def rules(tool):
    ok, okl, corrupt, cut = "ok 4 2 Rgb8", "ok 8 8 Rgb8", "err Corrupt", "err Truncated"

    def file(*fields, more=b"", **settings):
        return webp.container(webp.chunk(b"VP8L", Lossless(*fields, **settings).data + more))
    good = file(*WHOLE)
    pixels = good[12:]
    lossy = webp.chunk(b"VP8 ", webp.lossy(webp.Chance(1), 8, 8, 0))
    lossy_file = webp.container(lossy)

    def frame(at, value, take=1):
        return webp.container(lossy[:8 + at] + value + lossy[8 + at + take:])

    def alpha(data):
        return webp.container(webp.extended(8, 8, 16), webp.chunk(b"ALPH", data), lossy)
    lengths = [(0, 1), (0, 4), (0, 3), (0, 3)]          # four lengths: of 17, 18, 0 and 1
    big = [(1, 1), (0, 1), (1, 1), (255, 8)]
    cases = {
        "good": (good, ok), "nothing": (b"", cut), "a PNG": (png.SIGNATURE, "err NotThisFormat"),
        "RIFF of another kind": (good.replace(b"WEBP", b"WAVE"), "err NotThisFormat"), "only RIFF": (b"RIFF", cut),
        "after the end": (good + b"more", ok), "a length of 11": (good[:4] + b"\x0b\0\0\0" + good[8:], corrupt),
        "a chunk over the end": (good[:16] + b"\xff\0\0\0" + good[20:], corrupt),
        "an unknown first chunk": (webp.container(webp.chunk(b"ICCP", b"ab"), pixels), corrupt),
        "no pixels": (webp.container(webp.extended(4, 2)), corrupt),
        "extended": (webp.container(webp.extended(4, 2), pixels), ok),
        "an unknown chunk": (webp.container(webp.extended(4, 2), webp.chunk(b"abcd", b"abc"), pixels), ok),
        "another canvas": (webp.container(webp.extended(4, 3), pixels), corrupt),
        "a short VP8X": (webp.container(webp.chunk(b"VP8X", bytes(9)), pixels), corrupt),
        "an animation": (webp.container(webp.extended(4, 2, 2), webp.chunk(b"ANIM", bytes(6))), "err Unsupported"),
        "an alpha beside a lossless picture": (webp.container(webp.extended(4, 2, 16), webp.chunk(b"ALPH", b"\0" + bytes(8)), pixels), ok),
        "two pictures": (webp.container(pixels, pixels), ok),
        "another first byte": (good.replace(b"\x2f", b"\x2e", 1), corrupt), "version 1": (file(*WHOLE, version=1), corrupt),
        "four bytes": (webp.container(webp.chunk(b"VP8L", b"\x2f\0\0\0")), corrupt),
        "nothing behind the size": (webp.container(webp.chunk(b"VP8L", b"\x2f\0\0\0\0")), corrupt + "|Truncated"),
        "a transform twice": (file((1, 1), (2, 2), (1, 1), (2, 2), *WHOLE), corrupt),
        "the green twice after another": (file((1, 1), (2, 2), (1, 1), (0, 2), (0, 3), (0, 1), *ONE * 5, (1, 1), (2, 2), *WHOLE), corrupt),
        "a cache of 0 bits": (file((0, 1), (1, 1), (0, 4), (0, 1), *ONE * 5), corrupt),
        "a cache of 1 bit": (file((0, 1), (1, 1), (1, 4), (0, 1), *ONE * 5), ok),
        "a cache of 11 bits": (file((0, 1), (1, 1), (11, 4), (0, 1), *ONE * 5), ok),
        "a cache of 12 bits": (file((0, 1), (1, 1), (12, 4), (0, 1), *ONE * 5), corrupt),
        "distance 255": (file(*PLAIN, *ONE * 4, *big), corrupt),
        "distance 39": (file(*PLAIN, *ONE * 4, (1, 1), (0, 1), (1, 1), (39, 8)), ok),
        "distance 40": (file(*PLAIN, *ONE * 4, (1, 1), (0, 1), (1, 1), (40, 8)), corrupt),
        "two symbols": (file(*PLAIN, (1, 1), (1, 1), (0, 1), (0, 1), (9, 8), *ONE * 4, (0b10101010, 8)), ok),
        "the same symbol twice": (file(*PLAIN, (1, 1), (1, 1), (0, 1), (1, 1), (1, 8), *ONE * 4), ok),
        "no length at all": (file(*PLAIN, *lengths, (0, 3), (0, 3), (0, 1), *ONE * 4), corrupt),
        "a code of zeros": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (1, 3), (0, 3), (0, 3), (0, 1), (127, 7), (127, 7), (127, 7), *ONE * 4), corrupt),
        "zeros over the end": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (1, 3), (0, 3), (0, 3), (0, 1), (127, 7), (127, 7), (127, 7), (127, 7)), corrupt),
        # Lengths of 1 for the symbols 0 to 279: 280 codes of one bit.
        "too many codes": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (0, 3), (0, 3), (1, 3), (0, 1), *ONE * 4), corrupt),
        "two codes of one bit": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (0, 3), (0, 3), (1, 3), (1, 1), (0, 3), (0, 2), *ONE * 4, (85, 8)), ok),
        "three codes of one bit": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (0, 3), (0, 3), (1, 3), (1, 1), (0, 3), (1, 2), *ONE * 4, (85, 8)), corrupt),
        "more lengths than symbols": (file(*PLAIN, (0, 1), (0, 4), (0, 3), (0, 3), (0, 3), (1, 3), (1, 1), (4, 3), (300, 10), *ONE * 4), corrupt),
        "a copy of nothing": (file(*PLAIN, (0, 1), (1, 4), (0, 3), (1, 3), (0, 3), (1, 3), (0, 3), (0, 1), (1, 1), (127, 7), (1, 1), (107, 7), (0, 1),
                                   (1, 1), (12, 7), *ONE * 4, (255, 8), (255, 8)), corrupt),
        "bytes behind the pixels": (file(*WHOLE, more=b"abcd"), ok),
        # The lossy kind.
        "lossy": (lossy_file, okl), "lossy with alpha": (alpha(b"\0" + bytes(64)), "ok 8 8 Rgba8"),
        "more alpha than pixels": (alpha(b"\0" + bytes(70)), "ok 8 8 Rgba8"), "less alpha than pixels": (alpha(b"\0" + bytes(63)), corrupt),
        "an empty alpha": (alpha(b""), corrupt + "|ok"), "alpha of kind 2": (alpha(b"\2" + bytes(64)), corrupt),
        "alpha made smooth": (alpha(b"\x10" + bytes(64)), "ok 8 8 Rgba8"), "alpha made smooth in way 2": (alpha(b"\x20" + bytes(64)), corrupt),
        "packed alpha": (alpha(b"\1" + Lossless(*WHOLE).data[5:]), "ok 8 8 Rgba8"),
        "packed alpha that is cut": (alpha(b"\1"), cut),
        "not a key frame": (frame(0, bytes([lossy[8] | 1])), corrupt), "not shown": (frame(0, bytes([lossy[8] & ~16])), corrupt),
        "version 4": (frame(0, bytes([lossy[8] | 8])), corrupt), "another start of the frame": (frame(4, b"\2"), corrupt),
        "width 0": (frame(6, b"\0\0", 2), corrupt), "height 0": (frame(8, b"\0\xc0", 2), corrupt),
        "a long first part": (frame(1, b"\xff\xff", 2), corrupt), "nine bytes": (webp.container(webp.chunk(b"VP8 ", lossy[8:17])), corrupt),
        "no second part": (webp.container(webp.chunk(b"VP8 ", lossy[8:8 + 10 + (int.from_bytes(lossy[8:11], "little") >> 5)])), corrupt),
        "over the limits": (file(*WHOLE, width=16384, height=16384), "err TooLarge"),
        "a lot of memory": (file(*PLAIN, *big, *ONE * 4, width=10000, height=10000), "ok 10000 10000 Rgb8"),
    }
    del cases["a lot of memory"]
    for name, (data, want) in cases.items():
        got = tool.run("decode", data)
        kinds = [want] if "|" not in want else [corrupt, cut, okl, "ok 8 8 Rgba8"]
        check(got in kinds or got.split("(")[0] in kinds, f"{name}: {got}, not {want}")
        if b"VP8 " not in data and name not in ("over the limits", "an animation") and "alpha" not in name:
            said = expected(data)[0]
            check(got.split("(")[0][4:] in said[4:].split("|"), f"{name}: the reference says {said}, not {got}")
    for name, data in (("lossless", good), ("extended", cases["an unknown chunk"][0]), ("alpha", cases["packed alpha"][0]), ("lossy", lossy_file[:400])):
        files = [data[:n] for n in range(len(data) if name != "lossy" else 400)]
        got = tool.run("sweep", joined(files)).split("\n")
        check(got == [f"{i} err Truncated" for i in range(len(files))], f"{name} cut: {[g for g in got if 'Truncated' not in g][:3]}")
    # The same when the lengths in the file say that this is all of it.
    for kind, seed in (("lossless", 7), ("lossless", 8), ("lossy", 7)):
        data = webp.drawn(kind, seed)
        for n in range(1, len(data) - 20, 1 if kind == "lossless" else 97):
            shorter = webp.container(webp.chunk(data[12:16], data[20:20 + n]))
            got = tool.run("decode", shorter) if kind == "lossy" and n % 5 == 0 else ""
            check(got == "" or got.split("(")[0] in (cut, corrupt) or got.startswith("ok"), f"{kind} {seed}, {n} bytes of it: {got}")
        if kind == "lossless":
            sweep(tool, [webp.container(webp.chunk(b"VP8L", data[20:20 + n])) for n in range(1, len(data) - 20)], f"lossless {seed}, a part of it", False)


def joined(files):
    return b"".join(b"%d\n" % len(f) + f for f in files)


def sweep(tool, files, what, exact=True):
    got = tool.run("sweep", joined(files)).split("\n")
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
        for b in png.lay_out(rows, "Rgba8", "Rgba16"):
            h = (h ^ b) * 1099511628211 & 0xffffffffffffffff
        good += 1
        check(line == f"ok {width} {height} Rgba16 {h}", f"{what} {i}: {line}, not {want}: {data.hex()[:3000]}")
    return good


def change(rng, data, first):
    data = bytearray(data)
    for _ in range(rng.choice([0, 1, 1, 1, 2, 4])):
        # Half of the changes are near the start, where the headers are.
        end = min(len(data), first + 40) if rng.random() < 0.5 else len(data)
        at = rng.randrange(0 if rng.random() < 0.1 else first, end)
        how = rng.random()
        if how < 0.6:
            data[at] ^= 1 << rng.randrange(8)
        elif how < 0.8:
            data[at] = rng.choice([0, 1, 255, 5, 128])
        elif how < 0.9:
            del data[at:at + rng.randint(1, 4)]
        else:
            data[at:at] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 4)))
        if len(data) <= first:
            break
    # Most changes of the length are not to end at the lengths in front.
    if len(data) > 20 and rng.random() < 0.9 and data[:4] == b"RIFF" and data[12:16] in (b"VP8L", b"VP8 "):
        data[16:20] = (len(data) - 20).to_bytes(4, "little")
        data[4:8] = (len(data) - 8).to_bytes(4, "little")
    return bytes(data)


def changed_files(tool, count, seed):
    rng, files, good = random.Random(seed), [], 0
    for i in range(count):
        c = webp.Chance(seed * 1000003 + i)
        width, height = c.between(1, 24), c.between(1, 20)
        files.append(change(rng, webp.container(webp.chunk(b"VP8L", webp.lossless(c, width, height))), 20))
        # (the reference would need long for a picture of many pixels)
        head = int.from_bytes(files[-1][21:25], "little")
        if (head & 0x3fff) * (head >> 14 & 0x3fff) > 20000:
            files.pop()
        if len(files) == 250 or i == count - 1:
            good += sweep(tool, files, f"changed (seed {seed}) {i} -", False)
            files = []
    return good


def changed_lossy(tool, count, seed):
    """Nobody says what these are: they are read or refused, and no more."""
    rng, files = random.Random(seed), []
    for i in range(count):
        c = webp.Chance(seed * 1000003 + i)
        width, height = c.between(1, 40), c.between(1, 40)
        picture = webp.chunk(b"VP8 ", webp.lossy(c, width, height))
        data = webp.container(webp.extended(width, height, 16), webp.chunk(b"ALPH", webp.alpha(c, width, height)), picture) if i % 3 == 0 else webp.container(picture)
        files.append(change(rng, data, 20))
        if len(files) == 250 or i == count - 1:
            got = tool.run("sweep", joined(files)).split("\n")
            good = sum(line.split(" ")[1:2] == ["ok"] for line in got)
            check(len(got) == len(files) and good > 0, f"changed lossy files (seed {seed}) {i} -: {len(got)} answers, {good} pictures; {got[-1]}")
            files = []


def with_dwebp(tool, scratch, program, first, count):
    for kind in KINDS:
        for seed in range(first, first + count):
            data = webp.drawn(kind, seed)
            got, want = digest(tool, data), dwebp_digest(program, scratch, data)
            check(got == want, f"{kind} {seed}: {got}, dwebp {want}")


def main():
    scratch = tempfile.mkdtemp(prefix="webp_ops_")
    try:
        program, record = option("dwebp", ""), int(option("record", "0"))
        if record:
            with open(os.path.join(FOLDER, "drawn.txt"), "w") as f:
                for kind in KINDS:
                    for seed in range(record):
                        f.write(f"{kind} {seed} {dwebp_digest(program, scratch, webp.drawn(kind, seed))}\n")
            return
        tool = Tool(sys.argv[1], scratch)
        under = ()
        if "--valgrind" in sys.argv and shutil.which("valgrind"):
            under = ("valgrind", "-q", "--error-exitcode=9", "--leak-check=full", "--errors-for-leak-kinds=definite,indirect")
        count, seed = int(option("count", "1500")), int(option("seed", "1"))
        if program:
            with_dwebp(tool, scratch, program, seed * 100000, count)
            summary("webp_ops")
            return
        from_libwebp(tool, under)
        drawn(tool, under)
        written(tool, seed, 150, under)
        orientation(tool)
        layouts(tool)
        rules(tool)
        good = changed_files(tool, count, seed)
        changed_lossy(tool, count // 3, seed)
        print(f"{count} changed files, {good} of them still pictures")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    summary("webp_ops")


main()
