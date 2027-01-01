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
import base64
import json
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
FILES["bad/canvas_past_the_pages.fnt"] = bmfont(pages=2, line="lineHeight=8 base=6 scaleW=8000 scaleH=8000")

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
FILES["bad/pixels_missing.bmp"] = bmp(16000, 16000, pixels[:48])
FILES["bad/pixels_missing.png"] = png(16000, 16000, page)
FILES["bad/data_of_1_gb.png"] = png(16, 8, page).replace(b"\0\0\2\x13IDAT", b"\x3f\xff\xff\xffIDAT")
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
# Loads as a wave and not as a sound.
FILES["bad/rate_of_1_hz.wav"] = wav(16, 1, bytes(64), rate=1)
# Loads as a wave and not as music.
FILES["bad/rate_of_4_ghz.ogg"] = vorbis(rate=4000000000)
FILES["bad/comments_missing.ogg"] = vorbis(comment_count=100)
FILES["bad/comment_of_minus_one.ogg"] = vorbis(comment_size=0xFFFFFFFF)
FILES["bad/header_cut.ogg"] = vorbis(setup_size=60)
FILES["bad/length_of_32.ogg"] = vorbis(books=one_book((1, 16), (64, 24), (1, 2), (0, 40), (1, 1), (31, 5)))
FILES["bad/too_many_codes.ogg"] = vorbis(books=one_book((1, 16), (64, 24), (2, 2), *[(1, 6)] * 3, (0, 61), (0, 99)))
FILES["bad/table_leaves_int.ogg"] = vorbis(books=one_book((32768, 16), (32769, 24), (1, 1), (15, 5), (32769, 16), (1, 4),
                                                          (0, 64), (0, 4), (0, 1), (0, 4), (0, 99)))
FILES["bad/sixteen_million_codes.ogg"] = vorbis(books=one_book((1, 16), (0xFFFFFF, 24), (0, 1), (0, 1), (0, 99)))
FILES["bad/table_past_the_end.ogg"] = vorbis(books=one_book((8192, 16), (8192, 24), (1, 1), (12, 5), (8192, 14), (2, 4),
                                                            (0, 64), (15, 4), (0, 1), (0, 99)))

# ── Models ─────────────────────────────────────────────────────────────
# A square of four corners, or a triangle, in every format.

CORNERS = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
FACES = [0, 1, 2, 0, 2, 3]

SQUARE_OBJ = b"""# a square
mtllib square.mtl
o square
v 0 0 0
v 1.0 0 0
v 1e0 1 0
v 0 +10.0e-1 -0
vt 0 0
vt 1 1
vn 0 0 1
usemtl red
f 1/1/1 2/2/1 3/2/1
g other
usemtl blue
f -4 -3 -2 -1
f 1//1 2//1 3//1 4//1 3//1
"""
FILES["good/square.obj"] = SQUARE_OBJ
FILES["good/no_line_ending.obj"] = b"v 0 0 0\r\nv 1 0 0\rv 1 1 0\r\n\r\r\nf 1 2 3 "
FILES["good/octagon.obj"] = (b"v 1 0 0\nv 0.7 0.7 0\nv 0 1 0\nv -0.7 0.7 0\nv -1 0 0\nv -0.7 -0.7 0\nv 0 -1 0\nv 0.7 -0.7 0\nvn 0 0 1\n"
                             b"f 1//1 2//1 3//1 4//1 5//1 6//1 7//1 8//1\n")
FILES["good/two_objects.obj"] = (b"v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\no a\nf 1 2 3 4\nf 4 3 2 1\n"
                                 b"o b\nf 2 3 4 1\nf 1 4 3 2\nf 3 4 1\n")
FILES["good/square.mtl"] = (b"# two materials\nmap_Kd unnamed.png\nnewmtl red\nKa 0 0 0\nKd 1 0.5 0\nKs 2 -1 0\nKe 0 0 0\nNs 10\nNi 1.5\n"
                            b"d 1\nillum 2\nmap_Kd missing.png\nmap_Kd missing.png\nmap_Ks missing.png\nmap_bump missing.png\n"
                            b"newmtl blue\nTr 0.5\nKt 0 0 1\ndisp missing.png\nmap_Ka a\nmap_Ns a\nmap_d a\nbump missing.png")
FILES["good/forty_materials.mtl"] = b"".join(b"newmtl m%d\nKd 0 0 1\n" % i for i in range(40))
FILES["bad/no_face.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\no\n"
FILES["bad/corner_9.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nf 1 2 9\n"
FILES["bad/corner_before_the_first.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nf 1 2 -9\n"
FILES["bad/corner_leaves_int.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nf 1 2 99999999999999999999\n"
FILES["bad/normal_9.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nvt 0 0\nvn 0 0 1\nf 1/9/9 2/1/1 3/-9/-9\n"
FILES["bad/no_normals.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nf 1/1/1 2/1/1 3/1/1\n"
FILES["bad/no_corner_of_forty.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\nf" + b" 1" * 39 + b" 4\n"
FILES["bad/exponent.obj"] = b"v 0 0 0\nv 1e9999999999 0 0\nv 1 1e-9999999999 0\nf 1 2 3\n"
FILES["bad/two_returns.obj"] = b"\r\rv 0 0 0\r\rf\r\r"
FILES["bad/empty_words.obj"] = b"v 0 0 0\nv 1 0 0\nv 1 1 0\no \ng \nusemtl \nmtllib \nf 1 2 3\n"
FILES["bad/no_material.mtl"] = b"Kd 1 1 1\nmap_Kd a.png\nmap_Kd b.png\n"
FILES["bad/long_name.mtl"] = b"newmtl " + b"n" * 5000 + b"\nnewmtl \nKd nan inf 1e99\n"
FILES["bad/zeros.mtl"] = b"newmtl a\n" + b"\0\n" * 60


class Buffer:
    """The views and accessors of a glTF file and the bytes they are of."""
    def __init__(self):
        self.bytes, self.views, self.accessors = b"", [], []

    def view(self, data, stride=None, **more):
        self.bytes += bytes(-len(self.bytes) % 4)
        self.views.append({"buffer": 0, "byteOffset": len(self.bytes), "byteLength": len(data), **more})
        if stride:
            self.views[-1]["byteStride"] = stride
        self.bytes += data
        return len(self.views) - 1

    def add(self, code, kind, values, **more):
        component = {"b": 5120, "B": 5121, "h": 5122, "H": 5123, "I": 5125, "f": 5126}[code]
        width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}[kind]
        data = struct.pack("<%d%s" % (len(values), code), *values)
        self.accessors.append({"bufferView": self.view(data), "componentType": component, "count": len(values) // width,
                               "type": kind, **more})
        return len(self.accessors) - 1


def gltf(change=None, form="glb", bones=False):
    """change(document, buffer) is called before the file is put together."""
    b = Buffer()
    flat = [float(v) for c in CORNERS for v in c]
    attributes = {"POSITION": b.add("f", "VEC3", flat, min=[0, 0, 0], max=[1, 1, 0]),
                  "NORMAL": b.add("b", "VEC3", [0, 0, 127] * 4),
                  "TEXCOORD_0": b.add("H", "VEC2", [0, 0, 65535, 0, 65535, 65535, 0, 65535], normalized=True),
                  "COLOR_0": b.add("f", "VEC4", [1, 0.5, 0, 1] * 4)}
    document = {
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "translation": [0, 0, 1]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorFactor": [1, 0.5, 0, 1], "baseColorTexture": {"index": 0}}}],
        "textures": [{"source": 0}],
        "images": [{"mimeType": "image/png", "bufferView": b.view(png(2, 2, [bytes(8)] * 2))}],
        "meshes": [{"primitives": [{"attributes": attributes, "indices": b.add("H", "SCALAR", FACES), "material": 0}]}],
    }
    if bones:
        attributes["JOINTS_0"] = b.add("B", "VEC4", [0, 1, 0, 0] * 4)
        attributes["WEIGHTS_0"] = b.add("f", "VEC4", [0.5, 0.5, 0, 0] * 4)
        document["nodes"][0]["skin"] = 0
        document["nodes"] += [{"children": [2]}, {"translation": [0, 1, 0]}]
        document["scenes"][0]["nodes"].append(1)
        document["skins"] = [{"joints": [1, 2]}]
        times = b.add("f", "SCALAR", [0, 0.05])
        turns = b.add("f", "VEC4", [0, 0, 0, 1, 0, 0, 1, 0])
        moves = b.add("f", "VEC3", [0, 0, 0, 0, 1, 0] * 3)
        document["animations"] = [{"samplers": [{"input": times, "output": turns}, {"input": times, "output": moves, "interpolation": "CUBICSPLINE"},
                                                {"input": times, "output": moves, "interpolation": "STEP"}],
                                   "channels": [{"sampler": 0, "target": {"node": 1, "path": "rotation"}},
                                                {"sampler": 1, "target": {"node": 2, "path": "translation"}},
                                                {"sampler": 2, "target": {"node": 1, "path": "scale"}}]}]
    document.update(buffers=[{"byteLength": len(b.bytes)}], bufferViews=b.views, accessors=b.accessors)
    if change:
        change(document, b)
    if form == "gltf":
        document["buffers"][0].setdefault("uri", "data:application/octet-stream;base64," + base64.b64encode(b.bytes).decode())
        return json.dumps(document, separators=(",", ":")).encode()
    text = json.dumps(document, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    data = b.bytes + bytes(-len(b.bytes) % 4)
    body = le32(len(text)) + b"JSON" + text + le32(len(data)) + b"BIN\0" + data
    return b"glTF" + le32(2, 12 + len(body)) + body


def at(*path, value):
    """Sets one value of the document."""
    def change(document, _):
        for key in path[:-1]:
            document = document[key]
        document[path[-1]] = value
    return change


def triangle_gltf(document, b):
    """No indices, and what else is allowed."""
    primitive = document["meshes"][0]["primitives"][0]
    b.accessors += [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"}]
    primitive["attributes"] = {"POSITION": len(b.accessors) - 1}
    del primitive["indices"]


FILES["good/square.glb"] = gltf()
FILES["good/bones.glb"] = gltf(bones=True)
FILES["good/triangle.gltf"] = gltf(triangle_gltf, "gltf")
FILES["bad/four_bytes.glb"] = b"glTF"
FILES["bad/no_bytes.glb"] = gltf(lambda d, b: setattr(b, "bytes", b""))
FILES["bad/buffer_missing.gltf"] = gltf(at("buffers", 0, "uri", value="no_such_file.bin"), "gltf")
FILES["bad/text_is_short.gltf"] = gltf(at("buffers", 0, "byteLength", value=0x3FFFFFFF), "gltf")
FILES["bad/buffer_is_short.gltf"] = gltf(at("buffers", 0, "uri", value="square.obj"), "gltf")
FILES["bad/many_corners.glb"] = gltf(at("accessors", 0, "count", value=100000))
FILES["bad/no_corner.glb"] = gltf(lambda d, b: [a.update(count=0) for a in d["accessors"]])
FILES["bad/more_normals_than_corners.glb"] = gltf(at("accessors", 0, "count", value=3))
FILES["bad/index_9.glb"] = gltf(lambda d, b: setattr(b, "bytes", b.bytes[:-2] + le16(9)))
FILES["bad/view_after_the_end.glb"] = gltf(at("bufferViews", 0, "byteOffset", value=1 << 30))
FILES["bad/no_view.glb"] = gltf(lambda d, b: d["accessors"][0].pop("bufferView"))
FILES["bad/node_of_itself.glb"] = gltf(at("nodes", 0, "children", value=[0]))
FILES["bad/no_positions.glb"] = gltf(lambda d, b: d["meshes"][0]["primitives"][0]["attributes"].pop("POSITION"))
FILES["bad/colors_past_white.glb"] = gltf(at("materials", 0, "pbrMetallicRoughness", "baseColorFactor", value=[1e30, -5, 2, 1]))
FILES["bad/image_without_type.glb"] = gltf(lambda d, b: d["images"][0].pop("mimeType"))
FILES["bad/image_past_the_end.glb"] = gltf(at("bufferViews", 4, "byteLength", value=1 << 20))
FILES["bad/joint_200.glb"] = gltf(lambda d, b: setattr(b, "bytes", b.bytes.replace(bytes([0, 1, 0, 0]) * 4, bytes([200] * 16))), bones=True)
FILES["bad/no_joints.glb"] = gltf(at("skins", 0, "joints", value=[]), bones=True)
FILES["bad/animation_of_a_year.glb"] = gltf(lambda d, b: setattr(b, "bytes", b.bytes.replace(struct.pack("<f", 0.05), struct.pack("<f", 3e7))), bones=True)
FILES["bad/animation_has_no_end.glb"] = gltf(lambda d, b: setattr(b, "bytes", b.bytes.replace(struct.pack("<f", 0.05), struct.pack("<f", float("inf")))), bones=True)
FILES["bad/moved_by_four_numbers.glb"] = gltf(at("animations", 0, "samplers", 1, value={"input": 7, "output": 8}), bones=True)
FILES["bad/times_at_an_odd_byte.glb"] = gltf(lambda d, b: d["bufferViews"][d["accessors"][7]["bufferView"]].update(byteOffset=d["bufferViews"][d["accessors"][7]["bufferView"]]["byteOffset"] + 1), bones=True)
FILES["bad/fewer_poses_than_times.glb"] = gltf(lambda d, b: d["accessors"][-2].update(count=1), bones=True)


def iqm(header=None, vertex=0, triangles=FACES, mesh=(0, 4, 0, 2), parent=-1, mask=3, anim=(0, 2), arrays=None):
    """header: {field: value} put in after the file is made."""
    fields = ("version size flags num_text ofs_text num_meshes ofs_meshes num_vertexarrays num_vertexes ofs_vertexarrays "
              "num_triangles ofs_triangles ofs_adjacency num_joints ofs_joints num_poses ofs_poses num_anims ofs_anims num_frames "
              "num_framechannels ofs_frames ofs_bounds num_comment ofs_comment num_extensions ofs_extensions").split()
    head = dict.fromkeys(fields, 0)
    body = b""

    def put(data):
        nonlocal body
        body += data
        return 16 + 4 * len(fields) + len(body) - len(data)

    head.update(version=2, num_meshes=1, num_vertexes=4, num_triangles=2, num_joints=2, num_poses=2, num_anims=1, num_frames=2,
                num_framechannels=3)
    data = [(0, 7, 3, b"".join(struct.pack("<3f", *c) for c in CORNERS)), (1, 7, 2, struct.pack("<8f", 0, 0, 1, 0, 1, 1, 0, 1)),
            (2, 7, 3, struct.pack("<3f", 0, 0, 1) * 4), (4, 1, 4, bytes([0, 1, 0, 0]) * 4), (5, 1, 4, bytes([128, 127, 0, 0]) * 4),
            (6, 1, 4, bytes([255, 128, 0, 255]) * 4)]
    table = b"".join(le32(kind, 0, code, width, put(values) + vertex) for kind, code, width, values in data + (arrays or []))
    head.update(num_vertexarrays=len(data + (arrays or [])), ofs_vertexarrays=put(table))
    head.update(ofs_meshes=put(le32(6, 13, *mesh)), ofs_triangles=put(le32(*triangles)))
    joint = struct.pack("<10f", 0, 1, 0, 0, 0, 0, 1, 1, 1, 1)
    head.update(ofs_joints=put(struct.pack("<Ii", 1, -1) + joint + struct.pack("<Ii", 1, 0 if parent < 0 else parent) + joint))
    pose = struct.pack("<20f", 0, 1, 0, 0, 0, 0, 1, 1, 1, 1, *[0.001] * 10)
    head.update(ofs_poses=put(struct.pack("<iI", -1, mask) + pose + struct.pack("<iI", 0 if parent < 0 else parent, 0x200) + pose))
    head.update(ofs_anims=put(le32(20, *anim) + struct.pack("<fI", 30, 0)), ofs_frames=put(le16(0, 1, 2, 3, 4, 5)))
    text = b"\0bone\0square\0red.png\0turn\0"
    head.update(num_text=len(text), ofs_text=put(text))
    head.update(size=16 + 4 * len(fields) + len(body), **(header or {}))
    return b"INTERQUAKEMODEL\0" + le32(*[head[f] for f in fields]) + body


HUGE = 0x7FFFFFF0
FILES["good/square.iqm"] = iqm()
FILES["good/animation_alone.iqm"] = iqm(dict.fromkeys(("num_meshes", "num_triangles", "num_vertexarrays", "num_vertexes"), 0))
FILES["good/two_arrays_of_colors.iqm"] = iqm(arrays=[(6, 1, 4, bytes(16)), (0, 7, 3, bytes(48))])
FILES["bad/magic_only.iqm"] = b"INTERQUAKEMODEL\0" + le32(2)
FILES["bad/many_meshes.iqm"] = iqm({"num_meshes": HUGE, "num_anims": HUGE})
FILES["bad/many_triangles.iqm"] = iqm({"num_triangles": HUGE, "num_poses": HUGE})
FILES["bad/many_vertexes.iqm"] = iqm({"num_vertexes": HUGE, "num_frames": HUGE})
FILES["bad/many_arrays.iqm"] = iqm({"num_vertexarrays": HUGE, "num_framechannels": 0x10001, "num_frames": 0xFFFF})
FILES["bad/many_joints.iqm"] = iqm({"num_joints": HUGE})
FILES["bad/array_past_the_end.iqm"] = iqm(vertex=HUGE)
FILES["bad/names_past_the_end.iqm"] = iqm({"ofs_text": 0xFFFFFFF0})
FILES["bad/mesh_past_its_corners.iqm"] = iqm(mesh=(1, 4, 0, 2))
FILES["bad/mesh_past_its_triangles.iqm"] = iqm(mesh=(0, 4, 0xFFFFFFFF, 2))
FILES["bad/index_9.iqm"] = iqm(triangles=[0, 1, 2, 0, 2, 9])
FILES["bad/parent_9.iqm"] = iqm(parent=9)
FILES["bad/more_channels_than_frames_have.iqm"] = iqm(mask=0x3FF)
FILES["bad/frames_past_the_end.iqm"] = iqm(anim=(1, 2))


def vox(*chunks):
    return b"VOX " + le32(150) + b"".join(name + le32(len(data) if size is None else size, 0) + data for name, data, size in chunks)


VOXEL_SIZE = (b"SIZE", le32(3, 2, 17), None)
VOXELS = (b"XYZI", le32(4) + bytes([0, 0, 0, 1, 1, 0, 0, 2, 2, 1, 16, 255, 0, 1, 0, 1]), None)
PALETTE = (b"RGBA", bytes(range(256)) * 4, None)
FILES["good/voxels.vox"] = vox((b"MAIN", b"", None), VOXEL_SIZE, VOXELS, PALETTE)
FILES["good/two_models.vox"] = vox((b"PACK", le32(2), None), VOXEL_SIZE, VOXELS, (b"SIZE", le32(1, 1, 1), None),
                                   (b"XYZI", le32(1, 0x01000000), None))
FILES["bad/magic_only.vox"] = b"VOX "
FILES["bad/no_size.vox"] = vox(VOXELS, PALETTE)
FILES["bad/size_of_2_gb.vox"] = vox((b"SIZE", le32(1 << 31, 1 << 31, 1 << 31), None), VOXELS)
FILES["bad/size_0.vox"] = vox((b"SIZE", le32(0, 0, 0), None), VOXELS)
FILES["bad/voxel_outside.vox"] = vox((b"SIZE", le32(1, 1, 1), None), (b"XYZI", le32(1, 0x01FFFFFF), None))
FILES["bad/many_voxels.vox"] = vox(VOXEL_SIZE, (b"XYZI", le32(0xFFFFFFFF), None))
FILES["bad/short_palette.vox"] = vox(VOXEL_SIZE, VOXELS, (b"RGBA", bytes(8), None))
FILES["bad/long_chunk.vox"] = vox(VOXEL_SIZE, (b"nTRN", b"", 0xFFFFFFF0))
FILES["bad/half_a_chunk.vox"] = vox(VOXEL_SIZE, VOXELS) + b"RGB"


M3D_PICTURE = png(2, 1, [bytes([255, 0, 0, 255, 0, 0, 255, 255])])
M3D_TEXTS = b"model\0free\0nobody\0a test\0hip\0knee\0red\0sign\0walk\0picture\0flat\0a corner\0en\0"


def m3d_text(name):
    return bytes([M3D_TEXTS.index(name + b"\0")])


def m3d_chunk(kind, data, size=None):
    return kind + le32(len(data) + 8 if size is None else size) + data


def m3d_types(coordinate=0, vertex=0, text=0, color=3, texture=3, bone=3, weights=0, skin=3, frame=3, shape=3, face=3, voxel=0, voxel_type=0):
    """The size of each kind of number, as a power of two; 3 is none for most."""
    kinds = (coordinate, vertex, text, color, texture, bone, weights, skin, frame, shape, face, voxel, voxel_type)
    return sum(size << 2 * i for i, size in enumerate(kinds))


def m3d(types, *chunks, texts=M3D_TEXTS, before=b"", end=b"OMD3", inflated=False, size=None):
    body = m3d_chunk(b"HEAD", struct.pack("<fI", 1.0, types) + texts) + b"".join(chunks) + end
    body = before + (zlib.compress(body, 0) if inflated else body)
    return m3d_chunk(b"3DMO", body, size)


def m3d_mesh(*faces, kind=0):
    return m3d_chunk(b"MESH", b"".join(bytes([0x30 | kind]) + bytes(face) for face in faces))


def m3d_parts(**other):
    """The chunks of a model that has something of everything, but voxels."""
    corners = ((0, 0, 0, 0), (127, 0, 0, 0), (0, 127, 0, 0), (0, 0, 127, 0), (0, 0, 0, 127))
    parts = {
        "colors": m3d_chunk(b"CMAP", le32(0xFF0000FF, 0x80FFFFFF)),
        "corners_of_the_picture": m3d_chunk(b"TMAP", bytes([0, 0, 255, 0, 0, 255])),
        # x, y, z, w, a color and a skin
        "vertices": m3d_chunk(b"VRTS", b"".join(bytes(v) + bytes([i % 2, (0, 1, 1, 255, 255)[i]]) for i, v in enumerate(corners))),
        # a parent, a name, a position and an orientation; two weights and their bones
        "bones": m3d_chunk(b"BONE", bytes([2, 2]) + b"\xff" + m3d_text(b"hip") + bytes([0, 4]) + b"\0" + m3d_text(b"knee") + bytes([1, 4])
                           + bytes([255, 0, 0]) + bytes([100, 155, 0, 1])),
        "material": m3d_chunk(b"MTRL", m3d_text(b"red") + bytes([0, 0, 3]) + struct.pack("<f", 2.5) + bytes([8, 2])
                              + bytes([128]) + m3d_text(b"picture") + bytes([128]) + m3d_text(b"picture") + bytes([130]) + m3d_text(b"flat")),
        "second_material": m3d_chunk(b"MTRL", m3d_text(b"sign") + bytes([2, 1])),
        "surface": m3d_chunk(b"PROC", m3d_text(b"flat")),
        # the material red, faces with a texture and with a normal, the other material, a face without
        "faces": m3d_chunk(b"MESH", b"\0" + m3d_text(b"red") + bytes([0x33, 0, 0, 3, 1, 1, 3, 2, 2, 3])
                           + b"\0" + m3d_text(b"sign") + bytes([0x30, 0, 2, 1])),
        # a use of a material and a line of two points
        "shape": m3d_chunk(b"SHPE", m3d_text(b"flat") + b"\xff" + b"\0" + m3d_text(b"red") + b"\x1e" + le32(2) + bytes([0, 1])),
        "labels": m3d_chunk(b"LBLS", m3d_text(b"flat") + m3d_text(b"en") + b"\0" + bytes([1]) + m3d_text(b"a corner")),
        # its frames at 0 and 40 of 100 ms, each with one bone
        "animation": m3d_chunk(b"ACTN", m3d_text(b"walk") + le16(2) + le32(100) + le32(0) + bytes([1, 0, 0, 4]) + le32(40) + bytes([1, 1, 2, 0])),
        "picture": m3d_chunk(b"ASET", m3d_text(b"picture") + M3D_PICTURE),
        "not_a_picture": m3d_chunk(b"ASET", m3d_text(b"flat") + b"\x89PNG"),
        "of_another_kind": m3d_chunk(b"XTRA", b"abc"),
    }
    assert other.keys() <= parts.keys(), other.keys()
    return [other.get(name, part) for name, part in parts.items()]


M3D_ALL = m3d_types(color=0, texture=0, bone=0, weights=1, skin=0, frame=0, shape=0, face=0)
M3D_PLAIN = m3d_types()
M3D_CORNERS = m3d_chunk(b"VRTS", bytes([0, 0, 0, 127, 127, 0, 0, 127, 0, 127, 0, 127]))
M3D_VOXELS = m3d_types(color=0)
M3D_COLORS = m3d_chunk(b"CMAP", le32(0xFF0000FF, 0xFFFF0000))
# a color, a name, a rotation, a shape, a count of items and the items
M3D_VOXEL_KINDS = m3d_chunk(b"VOXT", b"\0" + m3d_text(b"red") + bytes([0, 0, 1]) + le16(3) + m3d_text(b"sign") + bytes([1, 0, 0, 0, 0]))


def m3d_voxels(place=(0, 0, 0), size=(3, 2, 2), runs=bytes([0x84, 0, 0x02, 1, 255, 0, 0x83, 1])):
    return m3d_chunk(b"VOXD", m3d_text(b"flat") + struct.pack("<3b3B", *place, *size) + bytes([0, 0]) + runs)


FILES["good/triangle.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)))
FILES["good/floats.m3d"] = m3d(m3d_types(coordinate=2, vertex=1, text=2), m3d_chunk(b"VRTS", struct.pack("<12f", 0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1)),
                               m3d_chunk(b"MESH", b"\x30" + le16(0, 1, 2)))
FILES["good/everything.m3d"] = m3d(M3D_ALL, *m3d_parts(), before=m3d_chunk(b"PRVW", M3D_PICTURE))
FILES["good/material_nothing_uses.m3d"] = m3d(M3D_ALL, *m3d_parts(faces=m3d_mesh((0, 1, 2))))
FILES["good/inflated.m3d"] = m3d(M3D_ALL, *m3d_parts(), inflated=True)
FILES["good/voxels.m3d"] = m3d(M3D_VOXELS, M3D_COLORS, M3D_VOXEL_KINDS, m3d_voxels(), m3d_voxels((-3, 5, 0), (1, 1, 200), bytes([0xFF, 0, 0xC7, 1])))
FILES["good/one_corner_without_a_normal.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 0, 1, 1, 2, 255), kind=2))
FILES["bad/magic_only.m3d"] = b"3DMO"
FILES["bad/head_cut.m3d"] = b"3DMO" + le32(16) + b"HEAD" + le32(8)
FILES["bad/longer_than_the_file.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), size=1 << 20)
FILES["bad/no_end.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), end=b"")
FILES["bad/preview_past_the_end.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), before=m3d_chunk(b"PRVW", b"", 0x7FFFFFF0))
FILES["bad/last_text_without_end.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), texts=b"model")
FILES["bad/deflated_to_nothing.m3d"] = m3d_chunk(b"3DMO", zlib.compress(b"HEAD", 0))
FILES["bad/chunk_of_0.m3d"] = m3d(M3D_PLAIN, m3d_chunk(b"VRTS", b"", 0))
FILES["bad/long_chunk.m3d"] = m3d(M3D_PLAIN, m3d_chunk(b"VRTS", b"", 0x7FFFFFFF))
FILES["bad/vertex_200.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 200)))
FILES["bad/normal_200.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 0, 1, 1, 2, 200), kind=2))
FILES["bad/no_vertices.m3d"] = m3d(M3D_PLAIN, m3d_mesh((0, 1, 2)))
FILES["bad/half_a_face.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1)))
FILES["bad/square.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), m3d_chunk(b"MESH", bytes([0x40, 0, 1, 2, 0])))
FILES["bad/name_past_the_end.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_chunk(b"MTRL", bytes([250])), m3d_mesh((0, 1, 2)))
FILES["bad/material_without_name.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_chunk(b"MTRL", b"\0"), m3d_chunk(b"MTRL", b"\0"), m3d_mesh((0, 1, 2)))
FILES["bad/asset_without_name.m3d"] = m3d(M3D_PLAIN, M3D_CORNERS, m3d_mesh((0, 1, 2)), m3d_chunk(b"ASET", b""))
for name, part, data in (
    ("color_9", "vertices", bytes([0, 0, 0, 0, 9, 255]) * 5),
    ("texture_corner_9", "faces", bytes([0x31, 0, 0, 1, 1, 2, 9])),
    ("many_bones", "bones", bytes([250, 1])),
    ("many_skins", "bones", b"\1\xfa\xff" + m3d_text(b"hip") + bytes([0, 4])),
    ("bone_in_itself", "bones", b"\1\0\0" + m3d_text(b"hip") + bytes([0, 4])),
    ("bone_at_vertex_99", "bones", b"\1\0\xff" + m3d_text(b"hip") + bytes([99, 4])),
    ("skin_of_bone_9", "bones", b"\1\1\xff" + m3d_text(b"hip") + bytes([0, 4]) + bytes([255, 0, 9])),
    ("half_a_property", "material", m3d_text(b"red") + bytes([3, 0])),
    ("many_points", "shape", m3d_text(b"flat") + b"\xff\x1e" + le32(0x7FFFFFFF) + bytes([0, 1])),
    ("half_a_shape", "shape", m3d_text(b"flat") + b"\xff\x23\0"),
    ("label_past_the_end", "labels", m3d_text(b"flat") + b"\0\0\1\xfa"),
    ("many_frames", "animation", m3d_text(b"walk") + le16(0xFFFF) + le32(100) + le32(0) + b"\0"),
    ("many_transforms", "animation", m3d_text(b"walk") + le16(1) + le32(100) + le32(0) + bytes([250, 0, 0, 4])),
    ("transform_of_bone_9", "animation", m3d_text(b"walk") + le16(1) + le32(100) + le32(0) + bytes([1, 9, 0, 4])),
    ("transform_to_vertex_99", "animation", m3d_text(b"walk") + le16(1) + le32(100) + le32(0) + bytes([1, 0, 99, 4])),
):
    kind = {"vertices": b"VRTS", "faces": b"MESH", "bones": b"BONE", "material": b"MTRL", "shape": b"SHPE", "labels": b"LBLS", "animation": b"ACTN"}[part]
    FILES[f"bad/{name}.m3d"] = m3d(M3D_ALL, *m3d_parts(**{part: m3d_chunk(kind, data)}))
# 49 days of poses, and no face, so that there is no model either
FILES["bad/animation_of_49_days.m3d"] = m3d(M3D_ALL, *m3d_parts(faces=b"", animation=m3d_chunk(b"ACTN", m3d_text(b"walk") + le16(1) + le32(0xFFFFFFFF, 0) + b"\0")))
FILES["bad/many_items.m3d"] = m3d(M3D_VOXELS, M3D_COLORS, m3d_chunk(b"VOXT", b"\0" + m3d_text(b"red") + bytes([0, 0, 255])), m3d_voxels())
FILES["bad/no_kinds_of_voxels.m3d"] = m3d(M3D_VOXELS, M3D_COLORS, m3d_voxels())
FILES["bad/half_the_voxels.m3d"] = m3d(M3D_VOXELS, M3D_COLORS, M3D_VOXEL_KINDS, m3d_voxels(runs=bytes([0x84, 0])))
FILES["bad/run_past_the_end.m3d"] = m3d(M3D_VOXELS, M3D_COLORS, M3D_VOXEL_KINDS, m3d_voxels(size=(100, 1, 1), runs=bytes([0x7F, 0])))
M3D_FAR = m3d_types(color=0, voxel=2)
FILES["bad/voxels_too_far.m3d"] = m3d(M3D_FAR, M3D_COLORS, M3D_VOXEL_KINDS,
                                      m3d_chunk(b"VOXD", m3d_text(b"flat") + le32(0x7FFFFFFF, 0, 0x80000000, 1, 1, 1) + bytes([0, 0, 0x80, 0])))
FILES["bad/many_voxels.m3d"] = m3d(M3D_FAR, M3D_COLORS, M3D_VOXEL_KINDS,
                                   m3d_chunk(b"VOXD", m3d_text(b"flat") + le32(0, 0, 0, 0x10000, 0x10000, 1) + bytes([0, 0, 0xFF, 0])))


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
