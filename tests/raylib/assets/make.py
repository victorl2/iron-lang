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



def adpcm(delta, steps):
    """Two blocks of the MS kind, 4 bits a value."""
    block = bytes([1]) + le16(delta, 1000, -1000) + steps * 28
    fmt = le16(2, 1) + le32(8000, 8000) + le16(len(block), 4, 32, 2 * (len(block) - 7) + 2, 7)
    fmt += le16(256, 0, 512, -256, 0, 0, 192, 64, 240, 0, 460, -208, 392, -232)
    data = block * 2
    return b"RIFF" + le32(20 + len(fmt) + len(data)) + b"WAVEfmt " + le32(len(fmt)) + fmt + b"data" + le32(len(data)) + data


FILES["good/adpcm.wav"] = adpcm(16, bytes([0x12, 0x3F, 0xE0, 0xD1, 0x2E, 0xF0, 0x01, 0x4D, 0xC1]))
FILES["good/not_numbers.wav"] = wav(32, 1, struct.pack("<4f", 0.5, float("nan"), float("-inf"), 2.0) * 16, kind=3)

FILES["bad/prediction_leaves_int.wav"] = adpcm(32767, bytes([0x88]))
FILES["bad/no_frames.wav"] = wav(16, 1, b"")
FILES["bad/claims_more.wav"] = wav(16, 2, tone[:64], claims=0x7FFFFFF0)
FILES["bad/four_bytes.wav"] = b"RIFF"
FILES["bad/nine_channels.qoa"] = qoa(100, [(9, 20, 9)])
FILES["bad/two_hundred_channels.qoa"] = qoa(100, [(200, 1, 200)])
FILES["bad/long_frame.qoa"] = qoa(20, [(1, 5200, 260)])
FILES["bad/frame_in_its_header.qoa"] = qoa(20, [(1, 20, 1, 9)])
FILES["bad/claims_more.qoa"] = qoa(0xFFFFFFF0, [(8, 20, 8)])
FILES["bad/no_frame.qoa"] = qoa(100, [(1, 0, 4)])

# ── Music ──────────────────────────────────────────────────────────────


def mod(rows, order=(0,), length=None, sample=pixels[:64], loop=(8, 40), channels=4, kind=b"M.K.", offset=0):
    """rows: {row: [(channel, sample, period, effect)]} of pattern 0. A loop is counted in bytes."""
    head = b"song".ljust(20, b"\0") + b"tone".ljust(22, b"\0") + be16(len(sample) // 2) + bytes([3, 48])
    head += be16(loop[0] // 2, loop[1] // 2) + bytes(30 * 30)
    head += bytes([len(order) if length is None else length, 127]) + bytes(order).ljust(128, b"\0") + kind
    pattern = bytearray(64 * 4 * channels)
    for row, notes in rows.items():
        for channel, number, period, effect in notes:
            at = 4 * (row * channels + channel)
            pattern[at:at + 4] = bytes([number & 0xF0 | period >> 8, period & 0xFF, number << 4 & 0xF0 | effect >> 8,
                                        effect & 0xFF])
    return head + bytes(pattern) * (max(order) + 1 if max(order) < 128 else 1) + sample


# A row for each effect the player has, as fast as it plays.
EFFECTS = [0xF01, 0xFFF, 0x037, 0x104, 0x204, 0x304, 0x4A7, 0x511, 0x621, 0x901, 0xA10, 0xC40, 0xE11, 0xE21, 0xE60,
           0xEA1, 0xEB1, 0xEC1, 0xEE1, 0xE62]
SONG = {i: [(i % 4, 1, 428 - 8 * i, e), ((i + 1) % 4, 1, 214, 0)] for i, e in enumerate(EFFECTS)}
SONG[len(EFFECTS)] = [(0, 1, 113, 0xD00)]

FILES["good/song.mod"] = mod(SONG)
FILES["good/starts_again.mod"] = mod({0: [(0, 1, 428, 0xF01)], 3: [(0, 0, 0, 0xB00)]})
FILES["bad/one_byte.mod"] = b"s"
FILES["bad/header_only.mod"] = mod(SONG)[:1084]
FILES["bad/pattern_200.mod"] = mod(SONG, order=(0, 200))
FILES["bad/long_song.mod"] = mod(SONG, length=255)
FILES["bad/division_99.mod"] = mod({0: [(0, 1, 428, 0xF01)], 1: [(0, 1, 428, 0xD99)]})
FILES["bad/loop_after_sample.mod"] = mod({0: [(0, 1, 113, 0xF01)]}, loop=(4096, 64))
FILES["bad/loop_of_four_bytes.mod"] = mod({0: [(0, 1, 1, 0xF01)]}, loop=(60, 4))
FILES["bad/turns_round.mod"] = mod({0: [(0, 1, 428, 0xF01)], 2: [(0, 0, 0, 0xE61), (1, 0, 0, 0xE62)]})


def xm(patterns, instruments, order=(0,), channels=2, linear=1, tempo=1, bpm=255, restart=0, length=None):
    """patterns: (rows, packed notes); instruments: bytes."""
    out = b"Extended Module: " + b"song".ljust(20) + b"\x1a" + b"make.py".ljust(20) + le16(0x0104)
    out += le32(276) + le16(len(order) if length is None else length, restart, channels, len(patterns), len(instruments),
                            linear, tempo, bpm)
    out += bytes(order).ljust(256, b"\0")
    for rows, notes, *size in patterns:
        out += le32(9) + b"\0" + le16(rows, size[0] if size else len(notes)) + notes
    return out + b"".join(instruments)


def xm_sample(data, kind=0, loop=(0, 0), note=0, size=None):
    """The header and the data. The kind: 1 loops, 16 has two bytes a value, 32 has two channels."""
    delta, last = b"", 0
    for b in data:
        delta += bytes([(b - last) & 0xFF])
        last = b
    return le32(len(data) if size is None else size, *loop) + bytes([48, 5, kind, 128, note & 0xFF, 0]) + bytes(22), delta


def xm_instrument(samples, points=3, count=None, sustain=1, loop=(0, 2), flags=7):
    out = b"tone".ljust(22, b"\0") + b"\0" + le16(len(samples) if count is None else count)
    if not samples:
        return le32(29) + out
    envelope = b"".join(le16(4 * i, 64 - 4 * i) for i in range(12))
    out += le32(40) + bytes(i % len(samples) for i in range(96)) + envelope * 2 + bytes([points, points])
    out += bytes([sustain, *loop] * 2 + [flags, flags, 1, 4, 3, 9]) + le16(4096) + bytes(22)
    return le32(4 + len(out)) + out + b"".join(s[0] for s in samples) + b"".join(s[1] for s in samples)


def notes(*rows):
    """A row is a (note, instrument, volume, effect, parameter) for each channel, or None."""
    return b"".join(b"\x80" if n is None else bytes(n) if n[0] else b"\x9e" + bytes(n[1:]) for row in rows for n in row)


XM_EFFECTS = [(1, 9), (2, 9), (3, 9), (4, 0x47), (5, 0x10), (6, 1), (7, 0x47), (8, 90), (9, 1), (10, 0x10), (12, 60), (14, 0x11),
              (14, 0x21), (14, 0x41), (14, 0x55), (14, 0x60), (14, 0x71), (14, 0x91), (14, 0xA1), (14, 0xB1), (14, 0xC1),
              (14, 0xD1), (14, 0xE1), (14, 0x62), (15, 3), (16, 60), (17, 1), (20, 1), (21, 2), (25, 0x10), (27, 0x82),
              (29, 0x11), (33, 0x11), (33, 0x21), (0, 0x47)]
XM_ROWS = [((40 + i, 1, 0x10 + 5 * i & 0xFF, *e), (60 if i % 3 else 97, 2, 0x60 + 5 * i & 0xFF, 0, 0))
           for i, e in enumerate(XM_EFFECTS)] + [((0, 2, 0, 0, 0), (0, 0, 0xF3, 13, 0))]
MONO = xm_instrument([xm_sample(pixels[:40], 1, (10, 20)), xm_sample(pixels[:30])])
STEREO = xm_instrument([xm_sample(pixels[:64], 49, (16, 32))], points=1)
SONG_PATTERN = (len(XM_ROWS), notes(*XM_ROWS))
SHORT_PATTERN = (2, notes(((49, 1, 0, 0, 0), None), (None, None)))
EMPTY_PATTERN = (1, b"")

FILES["good/linear.xm"] = xm([SONG_PATTERN], [MONO, STEREO])
FILES["good/amiga.xm"] = xm([SONG_PATTERN, EMPTY_PATTERN], [MONO, STEREO], order=(1, 0), linear=0)
FILES["good/longest_song.xm"] = xm([EMPTY_PATTERN], [], order=[0] * 256)
FILES["bad/sixty_bytes.xm"] = xm([SONG_PATTERN], [MONO, STEREO])[:60]
FILES["bad/no_channels.xm"] = xm([SONG_PATTERN], [MONO], channels=0)
FILES["bad/many_channels.xm"] = xm([(1, b"")], [], channels=0x101)
FILES["bad/no_patterns.xm"] = xm([], [MONO])
FILES["bad/pattern_missing.xm"] = xm([SONG_PATTERN], [MONO], order=(0, 9, 0))
FILES["bad/no_rows.xm"] = xm([(0, b"")], [MONO])
FILES["bad/many_rows.xm"] = xm([(0xFFFF, b"")] * 9, [], channels=0xFFFF)
FILES["bad/many_positions.xm"] = xm([EMPTY_PATTERN], [], length=0xFFFF)
FILES["bad/many_samples.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8])], count=0xFFFF)] * 9)
FILES["bad/no_tempo.xm"] = xm([SHORT_PATTERN], [MONO], tempo=0, bpm=0)
FILES["bad/starts_again_at_200.xm"] = xm([SHORT_PATTERN], [MONO], restart=200)
FILES["bad/notes_after_the_last.xm"] = xm([(1, notes(*[((49, 1, 0, 0, 0),) * 2] * 40))], [MONO])
FILES["bad/notes_past_the_end.xm"] = xm([(1, b"", 0xFFFF)], [])
FILES["bad/row_99.xm"] = xm([(2, notes(((49, 1, 0, 13, 0x99), None), (None, None)))], [MONO], order=(0, 0))
FILES["bad/envelope_of_200_points.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8])], points=200)])
FILES["bad/envelope_loops_at_250.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8])], sustain=250, loop=(251, 252))])
FILES["bad/loop_past_the_sample.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8], 1, (4, 4000))])])
FILES["bad/loop_after_the_sample.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8], 1, (4000, 0xFFFFFFF0))])])
FILES["bad/sample_of_4_gb.xm"] = xm([SHORT_PATTERN], [xm_instrument([xm_sample(pixels[:8], size=0xFFFFFFFF)])])
FILES["bad/repeats_no_sample.xm"] = xm([(2, notes(((0, 0, 0, 14, 0x91), (0, 0, 0, 27, 0x81)), (None, None)))], [], tempo=6)
FILES["bad/note_below_the_first.xm"] = xm([(2, notes(((1, 1, 0, 0, 0), None), (None, None)))],
                                          [xm_instrument([xm_sample(pixels[:8], note=-128)])], linear=0)
FILES["bad/period_0.xm"] = xm([(60, notes(((90, 1, 0, 1, 255), (90, 1, 0, 4, 0xFF)), *[((0, 0, 0, 1, 255), (0, 0, 0xB0, 1, 255))] * 59))],
                              [MONO], linear=0, tempo=31)
FILES["bad/turns_round.xm"] = xm([(3, notes((None, None), ((0, 0, 0, 14, 0x61), (0, 0, 0, 14, 0x62)), (None, None)))], [], tempo=1)


class Bits:
    """What Vorbis packs its headers and packets with: the lowest bit first."""
    def __init__(self):
        self.value, self.size = 0, 0

    def put(self, *fields):
        for value, bits in fields:
            self.value |= (value & (1 << bits) - 1) << self.size
            self.size += bits
        return self

    def bytes(self):
        return self.value.to_bytes((self.size + 7) // 8, "little")


def ogg_page(packets, kind, granule, number):
    lacing = b"".join(b"\xff" * (len(p) // 255) + bytes([len(p) % 255]) for p in packets)
    body = bytes([len(lacing)]) + lacing + b"".join(packets)
    head = b"OggS\0" + bytes([kind]) + struct.pack("<qII", granule, 1, number)
    crc = 0
    for b in head + bytes(4) + body:
        crc ^= b << 24
        for _ in range(8):
            crc = (crc << 1 ^ 0x04C11DB7 if crc & 1 << 31 else crc << 1) & 0xFFFFFFFF
    return head + le32(crc) + body


def codebook(bits, dimensions, lengths, sparse=False, values=None):
    """values: the numbers of a table every dimension is looked up in."""
    bits.put((0x564342, 24), (dimensions, 16), (len(lengths), 24), (0, 1), (sparse, 1))
    for length in lengths:
        if sparse:
            bits.put((length != 0, 1))
        if length or not sparse:
            bits.put((length - 1, 5))
    if values is None:
        bits.put((0, 4))
    else:       # -1 and up, by ones: 21 bits of mantissa, the exponent from 788
        bits.put((1, 4), (1 << 31 | 788 << 21 | 1, 32), (788 << 21 | 1, 32), (3, 4), (0, 1), *[(v, 4) for v in values])


def vorbis(channels=2, vendor=b"make.py", vendor_size=None, comments=(b"TITLE=tone",), comment_count=None, comment_size=None,
           books=None, frames=12, setup_size=None, last=0x04, granule=None, rate=8000):
    first = b"\1vorbis" + le32(0) + bytes([channels]) + le32(rate, 0, 0, 0) + bytes([0x76, 1])     # blocks of 64 and 128
    second = b"\3vorbis" + le32(len(vendor) if vendor_size is None else vendor_size) + vendor
    second += le32(len(comments) if comment_count is None else comment_count)
    second += b"".join(le32(len(c) if comment_size is None else comment_size) + c for c in comments) + b"\1"

    s = Bits()
    if books:
        books(s)
    else:
        s.put((3, 8))                                               # four books
        codebook(s, 1, [1, 2, 3, 3])                                # heights of the floor
        codebook(s, 2, [2, 2, 2, 2])                                # what each part of the residue is
        codebook(s, 2, [0] * 3 + [4] * 9 + [0] * 29, True, [0, 1, 2, 1, 0, 2])     # its values, 41 of them, 9 used
        codebook(s, 1, [11] * 40 + [1])                             # longer than the fast table
        s.put((0, 6), (0, 16))
        s.put((0, 6), (1, 16), (2, 5), (0, 4), (1, 4))              # a floor of two parts, of two classes
        s.put((1, 3), (0, 2), (1, 8), (0, 3), (1, 2), (0, 8), (1, 8), (4, 8))
        s.put((1, 2), (6, 4), (16, 6), (32, 6), (48, 6))
        s.put((1, 6))
        for kind in (1, 2):                                         # two residues of two classes
            s.put((kind, 16), (0, 24), (64, 24), (7, 24), (1, 6), (1, 8), (0, 3), (0, 1), (1, 3), (0, 1), (2, 8))
        s.put((1, 6))
        for residue in (0, 1):
            s.put((0, 16), (0, 1), (channels == 2, 1))
            if channels == 2:
                s.put((0, 8), (0, 1), (1, 1))                       # the second channel is the difference
            s.put((0, 2), (0, 8), (0, 8), (residue, 8))
        s.put((1, 6), (0, 1), (0, 32), (0, 8), (1, 1), (0, 32), (1, 8), (1, 1))
    third = b"\5vorbis" + s.bytes()
    third = third if setup_size is None else third[:setup_size]
    packets = []
    for i in range(frames):
        p = Bits().put((0, 1), (i % 3 == 2, 1))
        if i % 3 == 2:
            p.put((0, 2))
        for c in range(channels):
            p.put((1, 1), (60 + i, 7), (50 - i, 7))
            p.put((0x5A3C96 >> i, 20))
        p.put((0x9E3779B97F4A7C15F39CC0605CEDC834 >> i, 100))
        packets.append(p.bytes())
    out = ogg_page([first], 2, 0, 0) + ogg_page([second, third], 0, 0, 1)
    out += ogg_page(packets[:5], 0, 130, 2) + ogg_page(packets[5:9], 0, 280, 3)
    return out + ogg_page(packets[9:], last, 400 if granule is None else granule, 4)


def one_book(*fields):
    return lambda bits: bits.put((0, 8), (0x564342, 24), *fields)


FILES["good/tone.ogg"] = vorbis()
FILES["good/one_channel.ogg"] = vorbis(channels=1, comments=())
FILES["bad/vendor_of_2_gb.ogg"] = vorbis(vendor_size=0x7FFFFFF0)
FILES["bad/vendor_of_minus_one.ogg"] = vorbis(vendor_size=0xFFFFFFFF)
FILES["bad/many_comments.ogg"] = vorbis(comment_count=0x20000001)
FILES["bad/rate_of_4_ghz.wav"] = wav(16, 1, bytes(64), rate=4000000000)
# Loads as a wave and not as music.
FILES["bad/rate_of_4_ghz.ogg"] = vorbis(rate=4000000000)
FILES["bad/comments_missing.ogg"] = vorbis(comment_count=100)
FILES["bad/comment_of_minus_one.ogg"] = vorbis(comment_size=0xFFFFFFFF)
FILES["bad/header_cut.ogg"] = vorbis(setup_size=60)
FILES["bad/length_of_32.ogg"] = vorbis(books=one_book((1, 16), (64, 24), (1, 2), (0, 40), (1, 1), (31, 5)))
FILES["bad/too_many_codes.ogg"] = vorbis(books=one_book((1, 16), (64, 24), (2, 2), *[(1, 6)] * 3, (0, 61), (0, 99)))
FILES["bad/table_leaves_int.ogg"] = vorbis(books=one_book((32768, 16), (32769, 24), (1, 1), (15, 5), (32769, 16), (1, 4),
                                                          (0, 64), (0, 4), (0, 1), (0, 4), (0, 99)))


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
