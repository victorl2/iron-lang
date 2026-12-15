#!/usr/bin/env python3
"""Compare two PNG files pixel by pixel, with a tolerance.

Software OpenGL is deterministic on one machine but the last bit of a
blended or anti-aliased pixel can change between Mesa releases, so a
stored screenshot is compared with a tolerance instead of byte for byte:
a pixel differs when any channel is more than --channel apart, and the
images differ when more than --fraction of the pixels do.

Reads 8-bit RGB and RGBA PNGs without interlacing (what raylib writes),
using only the standard library.

Usage: png_compare.py [--channel N] [--fraction F] expected.png actual.png
Exit status: 0 the same within tolerance, 1 different, 2 unreadable.
"""
import struct
import sys
import zlib


def read_png(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("%s is not a PNG file" % path)
    pos, idat, width, height, channels = 8, b"", 0, 0, 0
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
            if depth != 8 or colour not in (2, 6) or interlace != 0:
                raise ValueError("%s: only 8-bit RGB or RGBA without interlacing is read" % path)
            channels = 3 if colour == 2 else 4
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    raw = zlib.decompress(idat)
    stride = width * channels
    rows, prev = [], bytearray(stride)
    pos = 0
    for _ in range(height):
        kind = raw[pos]
        line = bytearray(raw[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        if kind == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 255
        elif kind == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif kind == 3:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 255
        elif kind == 4:
            for i in range(stride):
                a = line[i - channels] if i >= channels else 0
                b = prev[i]
                c = prev[i - channels] if i >= channels else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pred = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                line[i] = (line[i] + pred) & 255
        elif kind != 0:
            raise ValueError("%s: unknown filter %d" % (path, kind))
        rows.append(line)
        prev = line
    return width, height, channels, rows


def main(argv):
    channel, fraction, files = 16, 0.005, []
    i = 1
    while i < len(argv):
        if argv[i] == "--channel":
            channel = int(argv[i + 1]); i += 2
        elif argv[i] == "--fraction":
            fraction = float(argv[i + 1]); i += 2
        else:
            files.append(argv[i]); i += 1
    if len(files) != 2:
        print(__doc__)
        return 2
    try:
        ew, eh, ec, erows = read_png(files[0])
        aw, ah, ac, arows = read_png(files[1])
    except (OSError, ValueError, zlib.error, struct.error, IndexError) as err:
        print("unreadable: %s" % err)
        return 2
    if (ew, eh) != (aw, ah):
        print("different size: expected %dx%d, got %dx%d" % (ew, eh, aw, ah))
        return 1
    differing, worst = 0, 0
    for y in range(eh):
        erow, arow = erows[y], arows[y]
        if ec == ac and erow == arow:
            continue
        for x in range(ew):
            delta = max(abs(erow[x * ec + k] - arow[x * ac + k]) for k in range(3))
            if delta > worst:
                worst = delta
            if delta > channel:
                differing += 1
    share = differing / float(ew * eh)
    print("%d of %d pixels differ by more than %d (%.4f%%, limit %.4f%%), largest difference %d" % (
        differing, ew * eh, channel, share * 100, fraction * 100, worst))
    return 0 if share <= fraction else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
