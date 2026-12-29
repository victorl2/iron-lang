"""png_reference.py: a small PNG reader and writer for image_ops.py.

It follows the specification one step at a time and takes only inflate and
CRC-32 from Python, so that it shares nothing with the reader it is compared
with. Pixels are lists of rows, a row is a list of samples as the file has
them.
"""
import struct
import zlib

SIGNATURE = b"\x89PNG\r\n\x1a\n"
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
DEPTHS = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
PASSES = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]
LAYOUTS = {"Gray8": (1, 1), "GrayAlpha8": (2, 1), "Rgb8": (3, 1), "Rgba8": (4, 1),
           "Gray16": (1, 2), "GrayAlpha16": (2, 2), "Rgb16": (3, 2), "Rgba16": (4, 2)}


class Bad(Exception):
    """A file the library has to refuse; the text is its error."""


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def predict(kind, line, i, step, above):
    a = line[i - step] if i >= step else 0
    b = above[i]
    c = above[i - step] if i >= step else 0
    return (0, a, b, (a + b) // 2, paeth(a, b, c))[kind]


def areas(width, height, interlaced):
    if not interlaced:
        return [(0, 0, 1, 1, width, height)]
    out = []
    for x, y, dx, dy in PASSES:
        columns, rows = (width - x + dx - 1) // dx, (height - y + dy - 1) // dy
        if columns > 0 and rows > 0:
            out.append((x, y, dx, dy, columns, rows))
    return out


def write(width, height, colour, depth, rows, interlaced=False, filters=None, palette=None, trns=None,
          split=None, level=6, extra=(), tail=b""):
    """`rows` are samples. `filters(y)` names the filter of the next row."""
    channels = CHANNELS[colour]
    raw = bytearray()
    n = 0
    for x0, y0, dx, dy, columns, lines in areas(width, height, interlaced):
        size = (columns * channels * depth + 7) // 8
        step = max(1, channels * depth // 8)
        above = bytes(size)
        for j in range(lines):
            source = rows[y0 + j * dy]
            samples = [source[(x0 + i * dx) * channels + c] for i in range(columns) for c in range(channels)]
            if depth == 16:
                line = b"".join(struct.pack(">H", s) for s in samples)
            elif depth == 8:
                line = bytes(samples)
            else:
                bits = "".join(format(s, f"0{depth}b") for s in samples).ljust(size * 8, "0")
                line = bytes(int(bits[k:k + 8], 2) for k in range(0, len(bits), 8))
            kind = filters(n) if filters else 0
            raw.append(kind)
            raw += bytes((line[i] - predict(kind, line, i, step, above)) & 255 for i in range(size))
            above = line
            n += 1
    packed = zlib.compress(bytes(raw), level) + tail
    out = SIGNATURE + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, int(interlaced)))
    for kind, body in extra:
        out += chunk(kind, body)
    if palette is not None:
        out += chunk(b"PLTE", bytes(v for rgb in palette for v in rgb))
    if trns is not None:
        out += chunk(b"tRNS", trns)
    size = split or max(len(packed), 1)
    for k in range(0, len(packed), size):
        out += chunk(b"IDAT", packed[k:k + size])
    return out + chunk(b"IEND", b"")


def read(data):
    """(width, height, layout name, pixels as 16-bit samples per channel in
    rows of tuples) of a PNG file. Raises Bad."""
    for i in range(8):
        if i >= len(data):
            raise Bad("Truncated")
        if data[i] != SIGNATURE[i]:
            raise Bad("NotThisFormat")
    at, last, head, palette, trns, packed, seen = 8, b"", None, None, None, b"", False
    while True:
        if len(data) - at < 8:
            raise Bad("Truncated")
        (length, kind) = struct.unpack(">I4s", data[at:at + 8])
        if length > 0x7fffffff or (not last and kind != b"IHDR"):
            raise Bad("Corrupt")
        if len(data) - at - 12 < length:
            raise Bad("Truncated")
        body = data[at + 8:at + 8 + length]
        if zlib.crc32(kind + body) != struct.unpack(">I", data[at + 8 + length:at + 12 + length])[0]:
            raise Bad("BadChecksum")
        if kind == b"IHDR":
            if last or length != 13:
                raise Bad("Corrupt")
            head = struct.unpack(">IIBBBBB", body)
            if not (1 <= head[0] < 1 << 31 and 1 <= head[1] < 1 << 31) or head[2] not in DEPTHS.get(head[3], ()):
                raise Bad("Corrupt")
            if head[4] or head[5] or head[6] > 1:
                raise Bad("Unsupported")
        elif kind == b"IDAT":
            if (seen and last != b"IDAT") or (head[3] == 3 and palette is None):
                raise Bad("Corrupt")
            seen = True
            packed += body
        elif kind == b"PLTE":
            if palette is not None or seen or trns is not None or head[3] in (0, 4) or not length or length % 3 or length > 768:
                raise Bad("Corrupt")
            if head[3] == 3 and length // 3 > 1 << head[2]:
                raise Bad("Corrupt")
            palette = [tuple(body[k:k + 3]) for k in range(0, length, 3)]
        elif kind == b"tRNS":
            if seen or trns is not None:
                raise Bad("Corrupt")
            if head[3] in (0, 2):
                if length != (2 if head[3] == 0 else 6):
                    raise Bad("Corrupt")
                trns = tuple(v & ((1 << head[2]) - 1) for v in struct.unpack(f">{length // 2}H", body))
            elif head[3] == 3:
                if palette is None or length > len(palette):
                    raise Bad("Corrupt")
                trns = body
        elif kind == b"IEND":
            if not seen:
                raise Bad("Corrupt")
            break
        elif not kind[0] & 0x20:
            raise Bad("Unsupported")
        last = kind
        at += 12 + length
    width, height, depth, colour, _, _, interlaced = head
    channels = CHANNELS[colour]
    need = sum(lines * (1 + (columns * channels * depth + 7) // 8)
               for _, _, _, _, columns, lines in areas(width, height, interlaced))
    if need // 1032 > len(packed):
        raise Bad("Truncated")
    if len(packed) < 2:
        raise Bad("Truncated")
    if (packed[0] & 15) != 8 or packed[0] >> 4 > 7 or (packed[0] << 8 | packed[1]) % 31 or packed[1] & 32:
        raise Bad("Corrupt")
    inflate = zlib.decompressobj()
    try:
        raw = inflate.decompress(packed, need + 1)
    except zlib.error as e:
        if "incorrect data check" in str(e) and len(zlib.decompressobj(-15).decompress(packed[2:], need + 1)) <= need:
            raise Bad("BadChecksum")
        raise Bad("Corrupt")
    if len(raw) > need:
        # Where the data is cut as well, a reader may say either.
        whole = zlib.decompressobj()
        try:
            whole.decompress(packed, 1 << 24)
        except zlib.error:
            raise Bad("Corrupt")
        raise Bad("Corrupt" if whole.eof else "Corrupt|Truncated")
    if not inflate.eof or len(raw) < need:
        raise Bad("Truncated")
    out = [[None] * width for _ in range(height)]
    k = 0
    top = (1 << depth) - 1
    for x0, y0, dx, dy, columns, lines in areas(width, height, interlaced):
        size = (columns * channels * depth + 7) // 8
        step = max(1, channels * depth // 8)
        above = bytes(size)
        for j in range(lines):
            kind = raw[k]
            if kind > 4:
                raise Bad("Corrupt")
            line = bytearray(raw[k + 1:k + 1 + size])
            for i in range(size):
                line[i] = (line[i] + predict(kind, line, i, step, above)) & 255
            above = bytes(line)
            k += size + 1
            for i in range(columns):
                p = []
                for c in range(channels):
                    s = i * channels + c
                    if depth == 16:
                        p.append(line[2 * s] << 8 | line[2 * s + 1])
                    else:
                        p.append(line[s * depth // 8] >> (8 - depth - s * depth % 8) & top)
                if colour == 3:
                    rgb = palette[p[0]] if p[0] < len(palette) else (0, 0, 0)
                    alpha = () if trns is None else (trns[p[0]] if p[0] < len(trns) else 255,)
                    pixel = tuple(v * 257 for v in rgb + alpha)
                else:
                    pixel = tuple(v * 65535 // top for v in p)
                    if trns is not None and colour in (0, 2):
                        pixel += (0 if tuple(p) == trns else 65535,)
                out[y0 + j * dy][x0 + i * dx] = pixel
    names = {1: "Gray", 2: "GrayAlpha", 3: "Rgb", 4: "Rgba"}
    return width, height, names[len(out[0][0])] + ("16" if depth == 16 else "8"), out


def lay_out(rows, native, layout):
    """The bytes of `rows` in a layout, by the rules of Bitmap.convert."""
    want, size = LAYOUTS[layout]
    wide = LAYOUTS[native][1] == 2
    out = bytearray()
    for row in rows:
        for p in row:
            have = len(p)
            rgb = p[:3] if have >= 3 else (p[0],) * 3
            alpha = p[-1] if have in (2, 4) else 65535
            if want >= 3:
                values = list(rgb)
            elif have < 3:
                values = [p[0]]
            elif wide:
                values = [(rgb[0] * 19595 + rgb[1] * 38470 + rgb[2] * 7471 + 32768) >> 16]
            else:
                values = [((rgb[0] // 257 * 19595 + rgb[1] // 257 * 38470 + rgb[2] // 257 * 7471 + 32768) >> 16) * 257]
            if want in (2, 4):
                values.append(alpha)
            for v in values:
                out += struct.pack("<H", v) if size == 2 else bytes([v >> 8])
    return bytes(out)
