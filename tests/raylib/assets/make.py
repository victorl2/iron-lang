#!/usr/bin/env python3
"""Write the asset files of test_raylib_assets (#1972) next to this script.

    good/   one small valid file of each format raylib reads from memory
    bad/    files that are wrong in a way that once made a decoder read or
            write outside its memory, never end, or show memory it had not
            written

The files are made here and are nobody's artwork: a font of three glyphs, a
picture of a few pixels, a moment of a tone. `make.py --check` compares what
is stored with what the script writes.
"""
import pathlib
import struct
import sys
import zlib

HERE = pathlib.Path(__file__).resolve().parent
FILES = {}


def be16(*v): return b"".join(struct.pack(">H", x & 0xFFFF) for x in v)
def be32(*v): return b"".join(struct.pack(">I", x & 0xFFFFFFFF) for x in v)
def le16(*v): return b"".join(struct.pack("<H", x & 0xFFFF) for x in v)
def le32(*v): return b"".join(struct.pack("<I", x & 0xFFFFFFFF) for x in v)


# ── Fonts ──────────────────────────────────────────────────────────────

def sfnt(tag, tables):
    """A font file: the directory of the tables, then the tables."""
    out, body = tag + be16(len(tables), 0, 0, 0), b""
    at = 12 + 16 * len(tables)
    for name, data in sorted(tables.items()):
        out += name.encode() + be32(0, at + len(body), len(data))
        body += data + b"\0" * (-len(data) % 4)
    return out + body


def cmap(segments):
    """Format 4: (first, last, glyph of the first)."""
    segs = segments + [(0xFFFF, 0xFFFF, 0)]
    n = len(segs)
    search = 1
    while search * 2 <= n:
        search *= 2
    table = be16(4, 16 + 8 * n, 0, 2 * n, 2 * search, search.bit_length() - 1, 2 * (n - search))
    table += be16(*[s[1] for s in segs]) + be16(0) + be16(*[s[0] for s in segs])
    table += be16(*[s[2] - s[0] for s in segs]) + be16(*[0] * n)
    return be16(0, 1, 3, 1) + be32(12) + table


def simple_glyph(contours):
    points = [p for c in contours for p in c]
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    out = be16(len(contours), min(xs), min(ys), max(xs), max(ys))
    end = -1
    for c in contours:
        end += len(c)
        out += be16(end)
    out += be16(0) + bytes(p[2] for p in points)
    for axis in (0, 1):
        last = 0
        for p in points:
            out += be16(p[axis] - last)
            last = p[axis]
    return out


ON, OFF = 1, 0
OUTLINE = [[(100, 0, ON), (900, 0, ON), (900, 700, OFF), (500, 1400, ON), (100, 700, OFF)],
           [(400, 200, OFF), (600, 200, OFF), (600, 400, OFF), (400, 400, OFF)]]


def truetype(glyphs, ascent=1600, descent=-400, last=None, loca=None):
    glyf, offsets = b"", [0]
    for g in glyphs:
        glyf += g + b"\0" * (len(g) % 2)
        offsets.append(len(glyf))
    n = len(glyphs)
    return sfnt(be32(0x00010000), {
        "head": be16(1, 0, 1, 0) + be32(0, 0x5F0F3CF5) + be16(0, 2048) + bytes(16)
                + be16(0, 0, 1000, 1500, 0, 8, 2, 0, 0),
        "hhea": be16(1, 0, ascent, descent, 0) + bytes(24) + be16(n),
        "hmtx": b"".join(be16(1000, 100) for _ in glyphs),
        "maxp": be32(0x00010000) + be16(n) + bytes(26),
        "loca": loca or be16(*[o // 2 for o in offsets]),
        "glyf": glyf,
        "cmap": cmap([(32, last or 32 + n - 2, 1)]),
    })


def composite(*parts):
    """(glyph, dx, dy) each."""
    out = be16(-1, 0, 0, 1000, 1500)
    for i, (glyph, dx, dy) in enumerate(parts):
        out += be16(0x0003 | (0x20 if i + 1 < len(parts) else 0), glyph, dx, dy)
    return out


def index(items):
    """A CFF INDEX."""
    if not items:
        return be16(0)
    offsets, at = b"", 1
    for it in [b""] + items:
        at += len(it)
        offsets += be16(at)
    return be16(len(items)) + b"\2" + offsets + b"".join(items)


def num(v):
    return b"\x1c" + be16(v)


def opentype(charstrings, subrs, gsubrs=()):
    header, name = bytes([1, 0, 4, 2]), index([b"Test"])
    strings, globals_ = index([]), index(list(gsubrs))
    chars, private = index(charstrings), num(6) + bytes([19])    # subrs follow the private dict
    # The top dict holds offsets of what follows it: its size does not depend on them.
    top_size = len(index([num(0) + bytes([17]) + num(0) + num(0) + bytes([18])]))
    at = len(header) + len(name) + top_size + len(strings) + len(globals_)
    private_at = at + len(chars)
    private = num(len(private)) + bytes([19])
    top = index([num(at) + bytes([17]) + num(len(private)) + num(private_at) + bytes([18])])
    assert len(top) == top_size
    n = len(charstrings)
    return sfnt(b"OTTO", {
        "head": be16(1, 0, 1, 0) + be32(0, 0x5F0F3CF5) + be16(0, 1000) + bytes(16)
                + be16(0, 0, 1000, 1500, 0, 8, 2, 0, 0),
        "hhea": be16(1, 0, 800, -200, 0) + bytes(24) + be16(n),
        "hmtx": b"".join(be16(600, 50) for _ in charstrings),
        "maxp": be32(0x00005000) + be16(n),
        "cmap": cmap([(32, 32 + n - 2, 1)]),
        "CFF ": header + name + top + strings + globals_ + chars + private + index(list(subrs)),
    })


RMOVETO, RLINETO, RRCURVETO, CALLSUBR, CALLGSUBR, RETURN, ENDCHAR = (bytes([b]) for b in (21, 5, 8, 10, 29, 11, 14))
SQUARE = num(50) + num(0) + RMOVETO + num(500) + num(0) + RLINETO + num(0) + num(700) + RLINETO
CURVE = num(-100) + num(0) + num(-100) + num(50) + num(-300) + num(-50) + RRCURVETO

simple = simple_glyph(OUTLINE)
space, notdef = b"", b""
GOOD_TTF = truetype([notdef, space, simple, composite((2, 0, 0), (2, 200, 100))])
GOOD_OTF = opentype([ENDCHAR, ENDCHAR, SQUARE + num(-107) + CALLSUBR + ENDCHAR],
                    [CURVE + num(-107) + CALLGSUBR + RETURN], [num(0) + num(-300) + RLINETO + RETURN])
FILES["good/font.ttf"] = GOOD_TTF
FILES["good/font.otf"] = GOOD_OTF

# The program of the issue, and a text that is no font.
FILES["bad/four_bytes.ttf"] = be32(0x00010000)
FILES["bad/text.ttf"] = b"This is not a font, it is a text of some length. " * 32
FILES["bad/no_glyphs_asked_for.ttf"] = GOOD_TTF.replace(cmap([(32, 34, 1)]), cmap([(9000, 9002, 1)]))
FILES["bad/glyph_of_itself.ttf"] = truetype([notdef, space, composite((2, 0, 0))])
FILES["bad/parts_multiply.ttf"] = truetype(
    [notdef, space] + [composite(*[(i + 1, 1, 1)] * 40) for i in range(2, 12)] + [simple], last=34)
FILES["bad/no_height.ttf"] = truetype([notdef, space, simple], ascent=0, descent=0)
FILES["bad/one_unit_high.ttf"] = truetype(
    [notdef, space, be16(1, -32768, -32768, 32767, 32767) + simple_glyph(OUTLINE[:1])[10:]], ascent=1, descent=0)
FILES["bad/one_point_off_the_curve.ttf"] = truetype([notdef, space, simple_glyph([[(10, 10, OFF)]])])
FILES["bad/glyph_past_the_end.ttf"] = truetype([notdef, space, simple], loca=be16(0, 0, 0xFFF0, 0xFFFF))
FILES["bad/no_first_move.otf"] = opentype([ENDCHAR, ENDCHAR, num(500) + num(0) + RLINETO + num(0) + num(700)
                                           + RLINETO + num(5) + num(5) + RMOVETO + ENDCHAR], [RETURN])
FILES["bad/subroutines_multiply.otf"] = opentype(
    [ENDCHAR, ENDCHAR, SQUARE + num(-107) + CALLSUBR + ENDCHAR],
    [(num(i + 1 - 107) + CALLSUBR) * 40 + RETURN for i in range(9)] + [num(1) + num(1) + RLINETO + RETURN])
FILES["bad/far_away.otf"] = opentype([ENDCHAR, ENDCHAR, SQUARE + (num(32767) + num(32767) + RLINETO) * 9 + ENDCHAR],
                                     [RETURN])
FILES["bad/offsets_leave_int.otf"] = GOOD_OTF.replace(
    index([ENDCHAR, ENDCHAR, SQUARE + num(-107) + CALLSUBR + ENDCHAR])[:9], be16(3) + b"\4" + be32(1, 0x7FFFFFFF)[:6])


def bmfont(pages=1, count=2, chars=2, line="lineHeight=8 base=6 scaleW=16 scaleH=8", end="\n"):
    text = "info face=test size=8\ncommon " + line + (f" pages={pages}" if pages is not None else "") + "\n"
    text += "".join(f'page id={i} file="page.png"\n' for i in range(pages or 0))
    text += f"chars count={count}\n"
    text += "\n".join(f"char id={65 + i} x={8 * i} y=0 width=7 height=8 xoffset=0 yoffset=0 xadvance=8 page={i % (pages or 1)} chnl=15"
                      for i in range(chars))
    return (text + end).encode()


FILES["good/font.fnt"] = bmfont()
FILES["good/two_pages.fnt"] = bmfont(pages=2)
FILES["bad/no_line_height.fnt"] = b"info\ncommon base=6\npage id=0\n"
FILES["bad/one_line.fnt"] = b"info face=test size=8"
FILES["bad/no_pages.fnt"] = bmfont(pages=0)
FILES["bad/minus_one_page.fnt"] = bmfont(pages=-1)
FILES["bad/many_glyphs.fnt"] = bmfont(count=2000000000)
FILES["bad/glyphs_missing.fnt"] = bmfont(count=40, end="")
FILES["bad/huge_page.fnt"] = bmfont(pages=2, line="lineHeight=8 base=6 scaleW=60000 scaleH=60000")

# ── Pictures ───────────────────────────────────────────────────────────


def png(width, height, rows, kind=6):
    def chunk(tag, data):
        return be32(len(data)) + tag + data + be32(zlib.crc32(tag + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", be32(width, height) + bytes([8, kind, 0, 0, 0]))
            + chunk(b"IDAT", zlib.compress(b"".join(b"\0" + r for r in rows), 0)) + chunk(b"IEND", b""))


def dds(width, height, data, flags, fourcc=0, bits=0, alpha=0, mips=0, linear=0):
    return (b"DDS " + le32(124, 0x1007, height, width, linear, 0, mips) + bytes(44)
            + le32(32, flags) + (fourcc if fourcc else le32(0)) + le32(bits, 0, 0, 0, alpha) + bytes(20) + data)


def qoi(width, height, body, channels=4):
    return b"qoif" + be32(width, height) + bytes([channels, 0]) + body + bytes([0, 0, 0, 0, 0, 0, 0, 1])


def bmp(width, height, data):
    return b"BM" + le32(54 + len(data), 0, 54, 40, width, height) + le16(1, 24) + le32(0, len(data), 0, 0, 0, 0) + data


def gif(width, height, frames, dispose=1):
    out = b"GIF89a" + le16(width, height) + bytes([0x80, 0, 0]) + bytes([0, 0, 0, 255, 255, 255])
    for body in frames:
        out += b"\x21\xf9\x04" + bytes([4 * dispose]) + le16(5) + b"\0\0" + b"\x2c" + le16(0, 0, width, height) + b"\0" + b"\2"
        out += bytes([len(body)]) + body + b"\0"
    return out + b"\x3b"


pixels = bytes((37 * i + 11) & 0xFF for i in range(4096))
page = [b"".join(b"\xff\xff\xff" + bytes([pixels[16 * y + x]]) for x in range(16)) for y in range(8)]
FILES["good/page.png"] = png(16, 8, page)
FILES["good/picture.bmp"] = bmp(4, 4, pixels[:48])
FILES["good/picture.qoi"] = qoi(4, 4, b"\xfe\x10\x20\x30" + b"\x6a" + b"\xa0\x88" + b"\xff\1\2\3\4" + b"\x35" + b"\xca")
FILES["good/frames.gif"] = gif(2, 2, [b"\x44\x0a", b"\x8c\x0a"])
FILES["good/previous_frame_again.gif"] = gif(2, 2, [b"\x44\x0a", b"\x8c\x0a"] * 2, dispose=3)
FILES["good/dxt1_levels.dds"] = dds(8, 8, pixels[:32 + 8 + 8 + 8], 4, b"DXT1", mips=4, linear=32)
FILES["good/dxt5.dds"] = dds(8, 4, pixels[:32], 4, b"DXT5", linear=32)
FILES["good/rgba_levels.dds"] = dds(4, 4, pixels[:64 + 16 + 4], 0x41, bits=32, alpha=0xFF000000, mips=3)
FILES["good/rgb.dds"] = dds(4, 2, pixels[:24], 0x40, bits=24)
FILES["good/r5g6b5.dds"] = dds(4, 2, pixels[:16], 0x40, bits=16)
FILES["good/a1r5g5b5.dds"] = dds(4, 2, pixels[:16], 0x41, bits=16, alpha=0x8000)
FILES["good/a4r4g4b4.dds"] = dds(4, 2, pixels[:16], 0x41, bits=16, alpha=0xF000)

FILES["bad/four_bytes.dds"] = b"DDS "
FILES["bad/header_only.dds"] = dds(64, 64, b"", 0x41, bits=32, alpha=0xFF000000)
FILES["bad/short_pixels.dds"] = dds(64, 64, pixels[:100], 0x40, bits=24)
FILES["bad/product_leaves_int.dds"] = dds(65536, 65536, pixels[:64], 0x41, bits=32, alpha=0xFF000000)
FILES["bad/no_width.dds"] = dds(0, 4, pixels[:64], 0x40, bits=16)
FILES["bad/levels_missing.dds"] = dds(8, 8, pixels[:32], 4, b"DXT1", mips=4, linear=32)
FILES["bad/thirty_levels.dds"] = dds(8, 8, pixels[:4000], 4, b"DXT1", mips=30, linear=32)
FILES["bad/linear_size_lies.dds"] = dds(64, 64, pixels[:64], 4, b"DXT5", linear=16)
FILES["bad/linear_size_huge.dds"] = dds(8, 8, pixels[:16], 4, b"DXT1", linear=0x7FFFFFFF)
FILES["bad/other_code.dds"] = dds(4, 4, pixels[:64], 4, b"DX10", linear=64)
FILES["bad/no_width.gif"] = gif(0, 2, [b"\x44\x0a"] * 3)
FILES["bad/one_byte.qoi"] = b"q"
FILES["bad/header_only.qoi"] = qoi(4, 4, b"")[:14]
FILES["bad/huge.qoi"] = qoi(20000, 19999, b"\xfd" * 4)
FILES["bad/five_channels.qoi"] = qoi(4, 4, b"\xcf", channels=5)

# ── Sound ──────────────────────────────────────────────────────────────


def wav(bits, channels, data, kind=1, claims=None, rate=8000):
    frame = bits // 8 * channels
    size = len(data) if claims is None else claims
    return (b"RIFF" + le32(36 + size) + b"WAVEfmt " + le32(16) + le16(kind, channels) + le32(rate, rate * frame)
            + le16(frame, bits) + b"data" + le32(size) + data)


def qoa(samples, frames):
    """frames: (channels, samples, slices[, size])."""
    out = b"qoaf" + be32(samples)
    for channels, count, slices, *size in frames:
        whole = 8 + 16 * channels + 8 * slices
        out += bytes([channels]) + (8000).to_bytes(3, "big") + be16(count, size[0] if size else whole)
        out += bytes(16 * channels) + (pixels * 6)[:8 * slices]
    return out


tone = b"".join(struct.pack("<h", 8000 if i % 16 < 8 else -8000) for i in range(256))
FILES["good/sixteen_bits.wav"] = wav(16, 1, tone)
FILES["good/eight_bits.wav"] = wav(8, 2, pixels[:256])
FILES["good/sixty_four_bits.wav"] = wav(64, 1, b"".join(struct.pack("<d", i % 16 / 16) for i in range(128)), kind=3)
FILES["good/tone.qoa"] = qoa(100, [(1, 100, 5)])
FILES["good/silence.mp3"] = (b"\xff\xfb\x90\xc4" + bytes(413)) * 3

FILES["bad/no_frames.wav"] = wav(16, 1, b"")
FILES["bad/claims_more.wav"] = wav(16, 2, tone[:64], claims=0x7FFFFFF0)
FILES["bad/four_bytes.wav"] = b"RIFF"
FILES["bad/nine_channels.qoa"] = qoa(100, [(9, 20, 9)])
FILES["bad/two_hundred_channels.qoa"] = qoa(100, [(200, 1, 200)])
FILES["bad/long_frame.qoa"] = qoa(20, [(1, 5200, 260)])
FILES["bad/frame_in_its_header.qoa"] = qoa(20, [(1, 20, 1, 9)])
FILES["bad/claims_more.qoa"] = qoa(0xFFFFFFF0, [(8, 20, 8)])
FILES["bad/no_frame.qoa"] = qoa(100, [(1, 0, 4)])


def main():
    check = "--check" in sys.argv[1:]
    stored = {str(p.relative_to(HERE)) for d in ("good", "bad") for p in (HERE / d).glob("*")}
    wrong = sorted(stored - FILES.keys())
    for name, data in FILES.items():
        path = HERE / name
        if check:
            if not path.is_file() or path.read_bytes() != data:
                wrong.append(name)
        else:
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(data)
    if wrong:
        sys.exit("not what make.py writes: " + ", ".join(wrong))
    print(f"raylib assets OK: {len(FILES)} files, {sum(map(len, FILES.values()))} bytes")


if __name__ == "__main__":
    main()
