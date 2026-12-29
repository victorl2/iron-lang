#!/usr/bin/env python3
"""image_ops.py: the image module against files made elsewhere (#3374).

One Iron program (image_tool.iron) is built once and run for every case.
What a file holds comes from png_reference.py, a reader and writer of PNG
that shares nothing with the library.

  1. PngSuite (pngsuite/, see its LICENSE): every picture in the layout of
     its file, the damaged ones refused with the right error.
  2. Generated pictures: every kind of pixel, plain and interlaced, every
     filter, sizes around the widths where the loops change, transparent
     colours, IDAT chunks of every small length.
  3. Every layout into every other one, into a buffer with guard bytes; a
     buffer one byte short is NoRoom.
  4. Pictures of every layout written at every level: the reference reads the
     same pixels from the file, and so does the library.
  5. Pictures larger than what the decoder keeps in memory at once.
  6. Files that break a rule of the format, one for each rule; a file cut at
     every byte; a picture over the limits; a small file that asks for a lot
     of memory.
  7. Files changed at random (fixed seeds), with the checksums put right so
     that the change reaches the code behind them: the library and the
     reference refuse the same files and read the same pixels.

With --sanitize the program is built with AddressSanitizer and
UndefinedBehaviorSanitizer, with --valgrind a part of the cases runs under
valgrind when it is installed. --count=N is the number of changed files,
--seed=N where they start, --flags=... goes to ironc.

Usage: image_ops.py IRONC_BIN [--sanitize] [--valgrind] [--count=N] [--seed=N] [--flags=...]
"""
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import png_reference as png  # noqa: E402

checks = 0
failures = []


def option(name, default):
    for a in sys.argv[2:]:
        if a.startswith(f"--{name}="):
            return a.split("=", 1)[1]
    return default


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        failures.append(what)
        print("FAIL", what, flush=True)
        if len(failures) > 20:
            sys.exit(1)


class Tool:
    def __init__(self, ironc, scratch):
        self.path = os.path.join(scratch, "image_tool")
        self.input, self.output = os.path.join(scratch, "in"), os.path.join(scratch, "out")
        env = dict(os.environ)
        if "--sanitize" in sys.argv:
            env["IRON_CFLAGS"] = "-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
        cmd = [ironc, "build", os.path.join(HERE, "image_tool.iron"), "-o", self.path] + option("flags", "").split()
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if r.returncode or "warning" in r.stderr + r.stdout:
            sys.exit(f"build failed:\n{r.stdout}{r.stderr}")

    def run(self, op, data, under=(), **settings):
        with open(self.input, "wb") as f:
            f.write(data)
        env = dict(os.environ, IM_OP=op, IM_IN=self.input, IM_OUT=self.output,
                   **{f"IM_{k.upper()}": str(v) for k, v in settings.items()})
        r = subprocess.run([*under, self.path], env=env, capture_output=True, text=True)
        if r.returncode:
            return f"stopped {r.returncode}: {r.stderr[-1500:]}"
        return r.stdout.strip()

    def pixels(self):
        with open(self.output, "rb") as f:
            return f.read()


def expected(data):
    """What the library has to print for `data`, and the picture."""
    try:
        width, height, layout, rows = png.read(data)
    except png.Bad as e:
        return f"err {e}", None
    return f"ok {width} {height} {layout}", rows


def compare(tool, data, what, under=()):
    line, rows = expected(data)
    got = tool.run("decode", data, under)
    if rows is None:
        check(got.split("(")[0][4:] in line[4:].split("|"), f"{what}: {got}, not {line}")
        return
    check(got == line, f"{what}: {got}, not {line}")
    if got == line:
        layout = line.split()[3]
        check(tool.pixels() == png.lay_out(rows, layout, layout), f"{what}: the pixels differ")


def suite(tool, under):
    folder = os.path.join(HERE, "pngsuite")
    names = sorted(n for n in os.listdir(folder) if n.endswith(".png"))
    check(len(names) == 176, f"PngSuite has {len(names)} files")
    for name in names:
        with open(os.path.join(folder, name), "rb") as f:
            data = f.read()
        compare(tool, data, name, under)
        check(name.startswith("x") == (expected(data)[1] is None), f"{name}: the reference")
        if not name.startswith("x"):
            check(tool.run("info", data) == expected(data)[0], f"{name}: info")


def picture(rng, width, height, colour, depth, smooth):
    channels = png.CHANNELS[colour]
    top = (1 << depth) - 1
    if not smooth:
        return [[rng.randint(0, top) for _ in range(width * channels)] for _ in range(height)]
    return [[min(top, max(0, (x * (c + 2) + y * 3) * top // (2 * (width + height) + 9) + rng.randint(-1, 1)))
             for x in range(width) for c in range(channels)] for y in range(height)]


def kinds():
    return [(colour, depth) for colour, depths in png.DEPTHS.items() for depth in depths]


def palette_of(rng, depth):
    return [tuple(rng.randrange(256) for _ in range(3)) for _ in range(1 << depth)]


def generated(tool, rng):
    sizes = [(1, 1), (2, 3), (3, 2), (4, 1), (5, 5), (7, 9), (8, 8), (9, 4), (17, 6), (33, 7), (70, 5)]
    for colour, depth in kinds():
        for interlaced in (False, True):
            for k, (width, height) in enumerate(sizes):
                rows = picture(rng, width, height, colour, depth, k % 2 == 0)
                palette = palette_of(rng, depth) if colour == 3 else None
                trns = None
                if k % 3 == 0 and colour in (0, 2):
                    trns = b"".join(struct.pack(">H", v) for v in rows[0][:png.CHANNELS[colour]])
                elif k % 3 == 0 and colour == 3:
                    trns = bytes(rng.randrange(256) for _ in range(rng.randint(1, len(palette))))
                for filters in ((lambda n: n % 5), (lambda n: 4 - n % 5)) if k > 4 else ((lambda n, k=k: (n + k) % 5),):
                    data = png.write(width, height, colour, depth, rows, interlaced, filters, palette, trns, split=k * 7 or None)
                    compare(tool, data, f"colour {colour} depth {depth} {width}x{height} interlaced {interlaced}")
    # Every length of IDAT, empty chunks among them.
    rows = picture(rng, 20, 9, 2, 8, True)
    for split in range(1, 40):
        compare(tool, png.write(20, 9, 2, 8, rows, split=split), f"IDAT of {split} bytes")
    whole = png.write(20, 9, 2, 8, rows)
    at = whole.index(b"IDAT") - 4
    compare(tool, whole[:at] + png.chunk(b"IDAT", b"") + whole[at:], "an empty IDAT first")
    # A large one, whose rows are those of the fast loops.
    for colour in (2, 6):
        rows = picture(rng, 301, 120, colour, 8, True)
        compare(tool, png.write(301, 120, colour, 8, rows, filters=lambda n: (n * 7 // 3) % 5), f"301x120 colour {colour}")


def one_long_block(count):
    """The zlib stream of `count` zeros as one block: literals, and matches of
    258 bytes with distance codes of 11 to 15 bits."""
    def codes(lengths):
        out, code = {}, 0
        for n in range(1, 16):
            for symbol, length in enumerate(lengths):
                if length == n:
                    out[symbol] = format(code, f"0{n}b")
                    code += 1
            code <<= 1
        return out

    literal = [0] * 286
    literal[285], literal[0], literal[256], literal[1] = 1, 2, 3, 3
    distance = list(range(1, 16)) + [15]
    lengths = [4] * 13 + [5] * 6
    order = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]
    # Numbers go lowest bit first, codes highest first.
    number = lambda v, n: format(v, f"0{n}b")[::-1]
    spelled, lit, far = codes(lengths), codes(literal), codes(distance)
    bits = [number(1, 1), number(2, 2), number(286 - 257, 5), number(16 - 1, 5), number(19 - 4, 4)]
    bits += [number(lengths[s], 3) for s in order] + [spelled[v] for v in literal + distance]
    singles = 300 + (count - 300) % 258
    bits += [lit[0]] * singles
    for k in range((count - singles) // 258):
        symbol = 10 + k % 6  # distances 33 to 256
        bits += [lit[285], far[symbol], number(k % (1 << (symbol // 2 - 1)), symbol // 2 - 1)]
    text = "".join(bits) + lit[256]
    text += "0" * (-len(text) % 8)
    body = int(text[::-1], 2).to_bytes(len(text) // 8, "little")
    return b"\x78\x9c" + body + struct.pack(">I", zlib.adler32(bytes(count)))


def large(tool, rng):
    """Pictures that go through the window of the decoder several times, by
    every kind of block, and what can be wrong with them."""
    def file(width, height, colour, depth, packed):
        return png.SIGNATURE + png.chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, 0)) + b"".join(
            png.chunk(b"IDAT", packed[k:k + 100000]) for k in range(0, len(packed), 100000)) + png.chunk(b"IEND", b"")

    def packer(level, strategy):
        z = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
        return lambda raw: z.compress(raw) + z.flush()

    def rows_of(width, height, step):
        size = width * step
        noise = [rng.randbytes(size) for _ in range(7)]
        flat = [bytes([v] * step) * width for v in (0, 9, 255)]
        few = [bytes(rng.choice(b"abcd") for _ in range(size)) for _ in range(3)]
        out = []
        for y in range(height):
            out.append(rng.choice(rng.choice([noise, flat, flat, few])))
        return out

    ways = [("stored", packer(0, zlib.Z_DEFAULT_STRATEGY)), ("level 1", packer(1, zlib.Z_DEFAULT_STRATEGY)),
            ("level 9", packer(9, zlib.Z_DEFAULT_STRATEGY)), ("no matches", packer(6, zlib.Z_HUFFMAN_ONLY)),
            ("fixed codes", packer(6, zlib.Z_FIXED)), ("runs", packer(6, zlib.Z_RLE))]
    for k, (how, pack) in enumerate(ways):
        width, height, colour, depth, step = (1100, 900, 2, 8, 3) if k % 2 == 0 else (60000, 12, 6, 16, 8)
        rows = rows_of(width, height, step)
        raw = bytearray()
        for y, row in enumerate(rows):
            kind = y * 7 // 3 % 5 if y % 50 == 1 else 2 * (y % 2)
            above = rows[y - 1] if y else bytes(len(row))
            raw.append(kind)
            if kind == 0:
                raw += row
            elif kind == 2:
                raw += bytes((a - b) & 255 for a, b in zip(row, above))
            else:
                raw += bytes((row[i] - png.predict(kind, row, i, step, above)) & 255 for i in range(len(row)))
        packed = pack(bytes(raw))
        what = f"large, {how}"
        data = file(width, height, colour, depth, packed)
        layout = "Rgb8" if step == 3 else "Rgba16"
        pixels = b"".join(rows)
        if depth == 16:
            swapped = bytearray(pixels)
            swapped[::2], swapped[1::2] = pixels[1::2], pixels[::2]
            pixels = bytes(swapped)
        got = tool.run("decode", data)
        check(got == f"ok {width} {height} {layout}", f"{what}: {got}")
        check(tool.pixels() == pixels, f"{what}: the pixels differ")
        if step == 3:
            rgba = bytearray(b"\xff") * (width * height * 4)
            for c in range(3):
                rgba[c::4] = pixels[c::3]
            got = tool.run("as", data, layout="Rgba8")
            check(got.startswith("ok"), f"{what} into RGBA: {got}")
            check(tool.pixels() == bytes(rgba), f"{what} into RGBA: the pixels differ")
        wrong_sum = packed[:-1] + bytes([packed[-1] ^ 1])
        early = bytearray(raw)
        early[0] = 5
        last = bytearray(raw)
        last[-(width * step + 1)] = 77
        for name, bad, error in [
                ("cut", packed[:len(packed) * 9 // 10], "Truncated"), ("cut in the checksum", packed[:-2], "Truncated"),
                ("another checksum", wrong_sum, "BadChecksum"), ("a row too few", zlib.compress(raw[:-(width * step + 1)], 1), "Truncated"),
                ("a byte too many", zlib.compress(bytes(raw) + b"x", 1), "Corrupt"),
                ("a window too many", zlib.compress(bytes(raw) + bytes(2000000), 1), "Corrupt"),
                ("a wrong filter in the first row", zlib.compress(early, 1), "Corrupt"),
                ("a wrong filter in the last row", zlib.compress(last, 1), "Corrupt")]:
            got = tool.run("decode", file(width, height, colour, depth, bytes(bad)))
            check(got.split("(")[0] == f"err {error}", f"{what}, {name}: {got}")
    # A single block over several windows, each match with a distance whose
    # code is longer than what the table of the decoder holds.
    packed = one_long_block(900 * 3301)
    check(zlib.decompress(packed) == bytes(900 * 3301), "the long block is a zlib stream")
    got = tool.run("decode", file(1100, 900, 2, 8, packed))
    check(got == "ok 1100 900 Rgb8", f"large, one long block: {got}")
    check(tool.pixels() == bytes(900 * 3300), "large, one long block: the pixels differ")
    # What the library writes itself.
    rows = rows_of(1000, 700, 4)
    pixels = b"".join(rows)
    for level in (1, 4, 6, 9):
        got = tool.run("encode", pixels, layout="Rgba8", width=1000, height=700, level=level)
        written = tool.pixels()
        check(got == f"ok {len(written)}", f"large, written at {level}: {got}")
        got = tool.run("as", written, layout="Rgba8")
        check(got.startswith("ok") and tool.pixels() == pixels, f"large, written at {level} and read: {got}")


def layouts(tool, rng):
    for colour, depth in kinds():
        for trns in (False, True):
            if trns and colour not in (0, 2, 3):
                continue
            rows = picture(rng, 11, 6, colour, depth, False)
            clear = None
            if trns:
                clear = b"\x00\x80\xff"[:1 << depth] if colour == 3 else b"".join(struct.pack(">H", v) for v in rows[0][:png.CHANNELS[colour]])
            data = png.write(11, 6, colour, depth, rows, colour == 6, lambda n: n % 5, palette_of(rng, depth) if colour == 3 else None, clear)
            _, _, native, pixels = png.read(data)
            for layout in png.LAYOUTS:
                what = f"colour {colour} depth {depth} trns {trns} as {layout}"
                check(tool.run("as", data, layout=layout) == f"ok 11 6 {layout}", what)
                check(tool.pixels() == png.lay_out(pixels, native, layout), f"{what}: the pixels differ")


def encoded(tool, rng, under):
    """Writes pictures, and reads the files with the reference."""
    sizes = [(1, 1), (1, 40), (40, 1), (2, 2), (11, 5), (12, 5), (31, 3), (33, 4), (43, 6), (200, 9), (1500, 3)]
    for layout, (channels, size) in png.LAYOUTS.items():
        for k, (width, height) in enumerate(sizes):
            for opaque in (False, True) if channels in (2, 4) else (False,):
                rows = picture(rng, width, height, {1: 0, 2: 4, 3: 2, 4: 6}[channels], 8 * size, k % 3 != 0)
                if opaque:
                    for row in rows:
                        row[channels - 1::channels] = [(1 << 8 * size) - 1] * width
                pixels = b"".join(struct.pack("<H", v) if size == 2 else bytes([v]) for row in rows for v in row)
                what = f"encode {layout} {width}x{height} opaque {opaque}"
                got = tool.run("encode", pixels, under if k < 7 else (), layout=layout, width=width, height=height, level=1 + k % 9)
                file = tool.pixels()
                check(got == f"ok {len(file)}", f"{what}: {got}")
                _, _, native, back = png.read(file)
                alone = all(p == 255 for p in pixels[channels * size - 1::channels * size]) and (size == 1 or all(
                    p == 255 for p in pixels[channels * size - 2::channels * size]))
                check(png.LAYOUTS[native] == (channels - int(channels in (2, 4) and alone), size), f"{what}: the file is {native}")
                check(png.lay_out(back, native, layout) == pixels, f"{what}: the pixels differ")
                compare(tool, file, what)


def head(width=4, height=2, depth=8, colour=2, compression=0, filters=0, interlace=0):
    return png.chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, compression, filters, interlace))


def rules(tool, rng):
    rows = [[1] * 12, [2] * 12]
    raw = zlib.compress(b"\0" + b"\1" * 12 + b"\0" + b"\2" * 12)
    idat, end, start = png.chunk(b"IDAT", raw), png.chunk(b"IEND", b""), png.SIGNATURE
    plte, trns = png.chunk(b"PLTE", b"abcdef"), png.chunk(b"tRNS", b"\0\1\0\1\0\1")
    indexed = png.chunk(b"IDAT", zlib.compress(b"\0\0\1\2\3" * 2))
    good = start + head() + idat + end
    cases = {
        "good": (good, "ok 4 2 Rgb8"),
        "nothing": (b"", "err Truncated"),
        "a GIF": (b"GIF89a..........", "err NotThisFormat"),
        "no IHDR": (start + idat + end, "err Corrupt"),
        "two IHDR": (start + head() + head() + idat + end, "err Corrupt"),
        "no IDAT": (start + head() + end, "err Corrupt"),
        "no IEND": (start + head() + idat, "err Truncated"),
        "after IEND": (good + b"more", "ok 4 2 Rgb8"),
        "width 0": (start + head(0) + idat + end, "err Corrupt"),
        "height 0": (start + head(4, 0) + idat + end, "err Corrupt"),
        "width 2^31": (start + head(1 << 31) + idat + end, "err Corrupt"),
        "depth 4 of RGB": (start + head(depth=4) + idat + end, "err Corrupt"),
        "colour 1": (start + head(colour=1) + idat + end, "err Corrupt"),
        "colour 7": (start + head(colour=7) + idat + end, "err Corrupt"),
        "compression 1": (start + head(compression=1) + idat + end, "err Unsupported"),
        "filter method 1": (start + head(filters=1) + idat + end, "err Unsupported"),
        "interlace 2": (start + head(interlace=2) + idat + end, "err Unsupported"),
        "unknown critical": (start + head() + png.chunk(b"ABCD", b"") + idat + end, "err Unsupported"),
        "unknown ancillary": (start + head() + png.chunk(b"abCd", b"xyz") + idat + end, "ok 4 2 Rgb8"),
        "suggested palette": (start + head() + plte + idat + end, "ok 4 2 Rgb8"),
        "two palettes": (start + head() + plte + plte + idat + end, "err Corrupt"),
        "palette late": (start + head() + idat + plte + end, "err Corrupt"),
        "palette of gray": (start + head(colour=0) + plte + idat + end, "err Corrupt"),
        "palette of 5 bytes": (start + head() + png.chunk(b"PLTE", b"abcde") + idat + end, "err Corrupt"),
        "palette of nothing": (start + head() + png.chunk(b"PLTE", b"") + idat + end, "err Corrupt"),
        "palette of 257": (start + head() + png.chunk(b"PLTE", b"abc" * 257) + idat + end, "err Corrupt"),
        "no palette": (start + head(colour=3) + indexed + end, "err Corrupt"),
        "palette over the depth": (start + head(colour=3, depth=1) + png.chunk(b"PLTE", b"abc" * 3) + indexed + end, "err Corrupt"),
        "index past the palette": (start + head(colour=3) + plte + indexed + end, "ok 4 2 Rgb8"),
        "tRNS late": (start + head() + idat + trns + end, "err Corrupt"),
        "two tRNS": (start + head() + trns + trns + idat + end, "err Corrupt"),
        "tRNS too short": (start + head() + png.chunk(b"tRNS", b"\0\1") + idat + end, "err Corrupt"),
        "tRNS before PLTE": (start + head(colour=3) + trns + plte + indexed + end, "err Corrupt"),
        "tRNS over PLTE": (start + head(colour=3) + plte + trns + indexed + end, "err Corrupt"),
        "IDAT apart": (start + head() + png.chunk(b"IDAT", raw[:5]) + png.chunk(b"teXt", b"") + png.chunk(b"IDAT", raw[5:]) + end, "err Corrupt"),
        "IDAT empty": (start + head() + png.chunk(b"IDAT", b"") + end, "err Truncated"),
        "too few rows": (start + head(4, 3) + idat + end, "err Truncated"),
        "too many rows": (start + head(4, 1) + idat + end, "err Corrupt"),
        "bytes after the pixels": (start + head() + png.chunk(b"IDAT", raw + b"xyz") + end, "ok 4 2 Rgb8"),
        "a dictionary": (start + head() + png.chunk(b"IDAT", b"\x78\xbb" + raw[2:]) + end, "err Corrupt"),
        "Adler-32": (start + head() + png.chunk(b"IDAT", raw[:-1] + bytes([raw[-1] ^ 1])) + end, "err BadChecksum"),
        "CRC": (start + head() + idat[:-1] + bytes([idat[-1] ^ 1]) + end, "err BadChecksum"),
        "filter 5": (start + head() + png.chunk(b"IDAT", zlib.compress((b"\5" + bytes(12)) * 2)) + end, "err Corrupt"),
        "chunk of 2^31": (start + head() + b"\x80\0\0\0IDAT" + raw + end, "err Corrupt"),
        "over the limits": (start + head(65536, 1) + idat + end, "err TooLarge(65536, 1)"),
        "too many pixels": (start + head(20000, 20000) + idat + end, "err TooLarge(20000, 20000)"),
        "a lot of memory": (start + head(10000, 10000, 16, 6) + idat + end, "err Truncated"),
    }
    for name, (data, want) in cases.items():
        got = tool.run("decode", data)
        check(got == want or got.split("(")[0] == want, f"{name}: {got}, not {want}")
        if "limits" not in name and "too many pixels" != name:
            check(expected(data)[0] == want, f"{name}: the reference says {expected(data)[0]}, not {want}")
    small = png.write(4, 2, 3, 8, [[0, 1, 2, 3], [3, 2, 1, 0]], palette=[(1, 2, 3)] * 4, trns=b"\1\2", split=9)
    sweep(tool, [small[:n] for n in range(len(small))], "cut")


def sweep(tool, files, what):
    got = tool.run("sweep", b"".join(b"%d\n" % len(f) + f for f in files)).split("\n")
    check(len(got) == len(files), f"{what}: {len(got)} answers for {len(files)} files: {got[-1]}")
    good = 0
    for i, (line, data) in enumerate(zip(got, files)):
        want, rows = expected(data)
        if rows is not None:
            width, height, layout = want.split()[1:]
            want = f"ok {width} {height} Rgba16 "
            h = 14695981039346656037
            for b in png.lay_out(rows, layout, "Rgba16"):
                h = (h ^ b) * 1099511628211 & 0xffffffffffffffff
            want += str(h)
            good += 1
        line = line.split(" ", 1)[1].split("(")[0]
        if line == "err TooLarge" and rows is None:
            # The reference has no limits, and refuses the file for another reason.
            line = want
        check(line == want or rows is None and line[4:] in want[4:].split("|"), f"{what} {i}: {line}, not {want}: {data.hex()[:3000]}")
    return good


def repaired(data):
    """`data` with the right checksum in every chunk that is whole."""
    out, at = bytearray(data), 8
    while at + 12 <= len(out):
        end = at + 8 + struct.unpack(">I", out[at:at + 4])[0]
        if end + 4 > len(out):
            break
        out[end:end + 4] = struct.pack(">I", zlib.crc32(out[at + 4:end]))
        at = end + 4
    return bytes(out)


def changed(tool, count, seed):
    rng = random.Random(seed)
    files, good = [], 0
    for i in range(count):
        colour, depth = rng.choice(kinds())
        width, height = rng.randint(1, 20), rng.randint(1, 12)
        palette = palette_of(rng, depth)[:rng.randint(1, 1 << depth)] if colour == 3 else None
        trns = None
        if rng.random() < 0.4 and colour in (0, 2, 3):
            trns = bytes(rng.randrange(256) for _ in range(rng.randint(1, len(palette)) if colour == 3 else 2 if colour == 0 else 6))
        rows = picture(rng, width, height, colour, depth, rng.random() < 0.5)
        data = bytearray(png.write(width, height, colour, depth, rows, rng.random() < 0.4, lambda n: rng.randrange(5), palette, trns,
                                   rng.choice([None, None, 1, 5, 30]), rng.choice([0, 1, 6])))
        for _ in range(rng.choice([0, 1, 1, 1, 2, 4])):
            at = rng.randrange(8, len(data))
            how = rng.random()
            if how < 0.6:
                data[at] ^= 1 << rng.randrange(8)
            elif how < 0.8:
                data[at] = rng.choice([0, 1, 255, 5, 128])
            elif how < 0.9:
                del data[at:at + rng.randint(1, 4)]
            else:
                data[at:at] = bytes(rng.randrange(256) for _ in range(rng.randint(1, 4)))
        files.append(repaired(data) if rng.random() < 0.9 else bytes(data))
        if len(files) == 500 or i == count - 1:
            good += sweep(tool, files, f"changed (seed {seed}) {i - len(files) + 1} +")
            files = []
    return good


def main():
    scratch = tempfile.mkdtemp(prefix="image_ops_")
    try:
        tool = Tool(sys.argv[1], scratch)
        under = ()
        if "--valgrind" in sys.argv and shutil.which("valgrind"):
            under = ("valgrind", "-q", "--error-exitcode=9", "--leak-check=full", "--errors-for-leak-kinds=definite,indirect")
        rng = random.Random(3374)
        suite(tool, under)
        generated(tool, rng)
        large(tool, rng)
        layouts(tool, rng)
        encoded(tool, rng, under)
        rules(tool, rng)
        count, seed = int(option("count", "3000")), int(option("seed", "1"))
        good = changed(tool, count, seed)
        print(f"{count} changed files, {good} of them still pictures")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    if failures:
        sys.exit(f"{len(failures)} of {checks} checks failed")
    print(f"image_ops OK: {checks} checks")


main()
