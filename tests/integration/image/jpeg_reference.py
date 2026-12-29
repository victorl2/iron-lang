"""jpeg_reference.py: a small JPEG reader and writer for jpeg_ops.py.

It follows ITU-T T.81 one bit at a time, so that it shares nothing with the
reader and the writer it is compared with. The transform and the enlarging of
the colours are written from the formulas in libjpeg's jidctint.c and
jdsample.c, one number at a time; jpegs/ holds files that say whether that
was done right.
"""
import heapq

ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
          35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]


class Bad(Exception):
    """A file the library has to refuse; the text is its error."""


def u16(b, at):
    return b[at] << 8 | b[at + 1]


# ---- reading ----------------------------------------------------------------

class Bits:
    """The bits between two markers."""

    def __init__(self, data, at):
        out = bytearray()
        while at < len(data):
            if data[at] == 255:
                if at + 1 >= len(data) or data[at + 1] != 0:
                    break
                at += 1
                out.append(255)
            else:
                out.append(data[at])
            at += 1
        self.next, self.value, self.left = at, int.from_bytes(out, "big"), 8 * len(out)

    def take(self, n):
        if n > self.left:
            raise Bad("Truncated|Corrupt")
        self.left -= n
        return self.value >> self.left & ((1 << n) - 1)

    def symbol(self, codes):
        code = 0
        for length in range(1, 17):
            code = code << 1 | self.take(1)
            if (length, code) in codes:
                return codes[length, code]
        raise Bad("Corrupt")

    def number(self, size):
        raw = self.take(size)
        return raw if size == 0 or raw >> (size - 1) else raw - (1 << size) + 1


class Part:
    pass


class Reader:
    def __init__(self, data):
        self.data, self.parts, self.quant, self.codes = data, [], {}, {}
        self.interval, self.jfif, self.adobe, self.orientation = 0, False, None, 1
        self.seen = {}

    def segments(self, at):
        """Up to the next scan: the place of its header, or None at the end."""
        d = self.data
        while True:
            if at >= len(d):
                raise Bad("Truncated")
            if d[at] != 255:
                raise Bad("Corrupt")
            while at < len(d) and d[at] == 255:
                at += 1
            if at >= len(d):
                raise Bad("Truncated")
            kind, at = d[at], at + 1
            if kind == 0xd9:
                return None
            if kind == 1 or 0xd0 <= kind <= 0xd7:
                continue
            if kind == 0xd8 or kind < 0xc0 or kind == 0xc8:
                raise Bad("Corrupt")
            if at + 2 > len(d):
                raise Bad("Truncated")
            length = u16(d, at)
            if length < 2:
                raise Bad("Corrupt")
            if at + length > len(d):
                raise Bad("Truncated")
            if kind == 0xda:
                if not self.parts:
                    raise Bad("Corrupt")
                return at
            body, at = d[at + 2:at + length], at + length
            if kind == 0xc4:
                self.read_codes(body)
            elif kind == 0xdb:
                self.read_quant(body)
            elif kind == 0xdd:
                if len(body) != 2:
                    raise Bad("Corrupt")
                self.interval = u16(body, 0)
            elif kind in (0xc0, 0xc1, 0xc2):
                self.frame(body, kind == 0xc2)
            elif kind < 0xd0 or kind in (0xdc, 0xde, 0xdf):
                raise Bad("Unsupported")
            elif kind == 0xe0 and body[:5] == b"JFIF\0":
                self.jfif = True
            elif kind == 0xee and body[:5] == b"Adobe" and len(body) >= 12:
                self.adobe = body[11]

    def read_quant(self, b):
        while b:
            wide, which = b[0] >> 4, b[0] & 15
            size = 64 * (1 + wide)
            if wide > 1 or which > 3 or len(b) < 1 + size:
                raise Bad("Corrupt")
            steps = [u16(b, 1 + 2 * i) if wide else b[1 + i] for i in range(64)]
            if 0 in steps:
                raise Bad("Corrupt")
            self.quant[which], b = steps, b[1 + size:]

    def read_codes(self, b):
        while b:
            kind, which = b[0] >> 4, b[0] & 15
            if kind > 1 or which > 3 or len(b) < 17:
                raise Bad("Corrupt")
            counts, symbols = b[1:17], b[17:17 + sum(b[1:17])]
            if len(symbols) < sum(counts) or len(symbols) > 256 or kind == 0 and any(s > 15 for s in symbols):
                raise Bad("Corrupt")
            codes, code, n = {}, 0, 0
            for length in range(1, 17):
                for _ in range(counts[length - 1]):
                    codes[length, code] = symbols[n]
                    code, n = code + 1, n + 1
                if code > 1 << length:
                    raise Bad("Corrupt")
                code <<= 1
            self.codes[kind, which], b = codes, b[17 + n:]

    def frame(self, b, progressive):
        if self.parts or len(b) < 6:
            raise Bad("Corrupt")
        if b[0] != 8:
            raise Bad("Unsupported" if b[0] == 12 else "Corrupt")
        self.progressive, self.height, self.width, n = progressive, u16(b, 1), u16(b, 3), b[5]
        if len(b) != 6 + 3 * n or self.width == 0:
            raise Bad("Corrupt")
        if self.height == 0 or n == 2 or n > 4:
            raise Bad("Unsupported")
        if n == 0:
            raise Bad("Corrupt")
        for i in range(n):
            p = Part()
            p.id, p.h, p.v, p.q = b[6 + 3 * i], b[7 + 3 * i] >> 4, b[7 + 3 * i] & 15, b[8 + 3 * i]
            if not (1 <= p.h <= 4 and 1 <= p.v <= 4 and p.q <= 3) or p.id in [o.id for o in self.parts]:
                raise Bad("Corrupt")
            if n == 1:
                p.h = p.v = 1
            self.parts.append(p)
        self.h, self.v = max(p.h for p in self.parts), max(p.v for p in self.parts)
        self.columns, self.rows = -(-self.width // (8 * self.h)), -(-self.height // (8 * self.v))
        for p in self.parts:
            p.width, p.height = -(-self.width * p.h // self.h), -(-self.height * p.v // self.v)
            p.stride, p.lines = self.columns * p.h, self.rows * p.v
            p.blocks = [[0] * 64 for _ in range(p.stride * p.lines)]
            p.state, p.steps = [None] * 64, None

    def scan(self, at):
        """Reads a scan and gives the place of the marker behind it."""
        b = self.data[at + 2:at + u16(self.data, at)]
        if not b or not 1 <= b[0] <= 4 or len(b) != 4 + 2 * b[0]:
            raise Bad("Corrupt")
        n, start, end, high, low = b[0], b[-3], b[-2], b[-1] >> 4, b[-1] & 15
        if not self.progressive:
            start, end, high, low = 0, 63, 0, 0
        elif start > end or end > 63 or start == 0 and end > 0 or start > 0 and n > 1 or low > 13 or high not in (0, low + 1):
            raise Bad("Corrupt")
        chosen, tables = [], []
        for i in range(n):
            found = [k for k, p in enumerate(self.parts) if p.id == b[1 + 2 * i]]
            dc, ac = b[2 + 2 * i] >> 4, b[2 + 2 * i] & 15
            if not found or chosen and found[0] <= chosen[-1] or dc > 3 or ac > 3:
                raise Bad("Corrupt")
            if start == 0 and high == 0 and (0, dc) not in self.codes or end > 0 and (1, ac) not in self.codes:
                raise Bad("Corrupt")
            p = self.parts[found[0]]
            if p.steps is None:
                if p.q not in self.quant:
                    raise Bad("Corrupt")
                p.steps = self.quant[p.q]
            chosen.append(found[0])
            tables.append((self.codes.get((0, dc)), self.codes.get((1, ac))))
            for k in range(start, end + 1):
                if self.progressive and (p.state[k] != (None if high == 0 else high) or start > 0 and p.state[0] is None):
                    raise Bad("Corrupt")
                if not self.progressive and p.state[k] is not None:
                    raise Bad("Corrupt")
                p.state[k] = low
        parts = [self.parts[k] for k in chosen]
        if n > 1 and sum(p.h * p.v for p in parts) > 10:
            raise Bad("Corrupt")
        if n == 1:
            p = parts[0]
            units = [[(0, y * p.stride + x)] for y in range(-(-p.height // 8)) for x in range(-(-p.width // 8))]
        else:
            units = [[(i, (y * p.v + v) * p.stride + x * p.h + h) for i, p in enumerate(parts) for v in range(p.v) for h in range(p.h)]
                     for y in range(self.rows) for x in range(self.columns)]
        bits = Bits(self.data, at + len(b) + 2)
        before, run = [0] * n, 0
        for u, unit in enumerate(units):
            if self.interval and u and u % self.interval == 0:
                at = bits.next
                while at < len(self.data) and self.data[at] == 255:
                    at += 1
                if at >= len(self.data):
                    raise Bad("Truncated")
                if self.data[at] != 0xd0 + (u // self.interval - 1) % 8:
                    raise Bad("Corrupt")
                bits = Bits(self.data, at + 1)
                before, run = [0] * n, 0
            for i, place in unit:
                block, (dc, ac) = parts[i].blocks[place], tables[i]
                if start == 0:
                    if high == 0:
                        before[i] += bits.number(bits.symbol(dc))
                        block[0] = before[i] << low
                    elif bits.take(1):
                        block[0] |= 1 << low
                    if not self.progressive:
                        self.sequential(bits, ac, block)
                elif high == 0:
                    run = self.first(bits, ac, block, start, end, low, run)
                else:
                    run = self.more(bits, ac, block, start, end, low, run)
        return bits.next

    @staticmethod
    def sequential(bits, ac, block):
        k = 1
        while k < 64:
            symbol = bits.symbol(ac)
            zeros, size = symbol >> 4, symbol & 15
            if size == 0 and zeros < 15:
                return
            k += zeros
            if k > 63:
                raise Bad("Corrupt")
            block[k] = bits.number(size)
            k += 1

    @staticmethod
    def first(bits, ac, block, k, end, low, run):
        if run:
            return run - 1
        while k <= end:
            symbol = bits.symbol(ac)
            zeros, size = symbol >> 4, symbol & 15
            if size == 0 and zeros < 15:
                return (1 << zeros) + bits.take(zeros) - 1
            k += zeros
            if size:
                if k > end:
                    raise Bad("Corrupt")
                block[k] = bits.number(size) << low
            k += 1
        return 0

    @staticmethod
    def more(bits, ac, block, k, end, low, run):
        def correct(k):
            # The number is put together from its bits: a bit that is already
            # there is not added again.
            value = signed(block[k])
            if bits.take(1) and not value & 1 << low:
                block[k] = value + (1 << low if value > 0 else -(1 << low))
        if not run:
            while k <= end:
                symbol = bits.symbol(ac)
                zeros, size = symbol >> 4, symbol & 15
                if size > 1:
                    raise Bad("Corrupt")
                if size == 0 and zeros < 15:
                    run = (1 << zeros) + bits.take(zeros)
                    break
                made = 0
                if size:
                    made = 1 << low if bits.take(1) else -(1 << low)
                while k <= end:
                    if signed(block[k]) != 0:
                        correct(k)
                    elif zeros == 0:
                        break
                    else:
                        zeros -= 1
                    k += 1
                if made:
                    if k > end:
                        raise Bad("Corrupt")
                    block[k] = made
                k += 1
            if not run:
                return 0
        for k in range(k, end + 1):
            if signed(block[k]) != 0:
                correct(k)
        return run - 1


def signed(v, bits=16):
    return (v + (1 << bits - 1) & (1 << bits) - 1) - (1 << bits - 1)


def limited(v):
    return max(-32768, min(32767, v))


def turn(line, shift):
    """Eight numbers through the inverse transform of jidctint.c."""
    a0, a1, a2, a3, a4, a5, a6, a7 = line
    z = (a2 + a6) * 4433
    t2, t3 = z - a6 * 15137, z + a2 * 6270
    t0, t1 = (a0 + a4) << 13, (a0 - a4) << 13
    e = t0 + t3, t1 + t2, t1 - t2, t0 - t3
    z1, z2, z3, z4 = a7 + a1, a5 + a3, a7 + a3, a5 + a1
    z5 = (z3 + z4) * 9633
    z1, z2, z3, z4 = z1 * -7373, z2 * -20995, z3 * -16069 + z5, z4 * -3196 + z5
    o = a1 * 12299 + z1 + z4, a3 * 25172 + z2 + z3, a5 * 16819 + z2 + z4, a7 * 2446 + z1 + z3
    out = [e[i] + o[i] for i in range(4)] + [e[i] - o[i] for i in (3, 2, 1, 0)]
    return [limited(signed(v + (1 << shift - 1), 32) >> shift) for v in out]


def samples(block, steps):
    """The 64 samples of a block, row by row."""
    if not any(block[1:]):
        dc = limited(4 * signed(block[0] * steps[0]))
        return [max(0, min(255, (dc + 16 >> 5) + 128))] * 64
    n = [0] * 64
    for k in range(64):
        n[ZIGZAG[k]] = signed(block[k] * steps[k])
    columns = [turn(n[x::8], 11) for x in range(8)]
    rows = [turn([c[y] for c in columns], 18) for y in range(8)]
    return [max(0, min(255, v + 128)) for row in rows for v in row]


def enlarge(p, reader):
    """The rows of a part, as wide and as high as the picture."""
    plane = [bytearray(8 * p.stride) for _ in range(8 * p.lines)]
    for i, block in enumerate(p.blocks):
        pixels, x, y = samples(block, p.steps), i % p.stride * 8, i // p.stride * 8
        for j in range(8):
            plane[y + j][x:x + 8] = bytes(pixels[8 * j:8 * j + 8])
    plane = [row[:p.width] for row in plane[:p.height]]
    twice_x, twice_y = 2 * p.h == reader.h and p.width > 2, 2 * p.v == reader.v
    same_x, same_y = p.h == reader.h, p.v == reader.v
    out = []
    for y in range(reader.height):
        near = plane[y * p.v // reader.v]
        if twice_y and (twice_x or same_x):
            k = y // 2
            other = plane[max(0, min(p.height - 1, k + (1 if y & 1 else -1)))]
            sums = [3 * a + b for a, b in zip(near, other)]
            if same_x:
                out.append([s + 1 + (y & 1) >> 2 for s in sums])
                continue
            line = []
            for x, s in enumerate(sums):
                line += [3 * s + sums[max(0, x - 1)] + 8 >> 4, 3 * s + sums[min(p.width - 1, x + 1)] + 7 >> 4]
            out.append(line)
        elif same_y and twice_x:
            line = []
            for x, s in enumerate(near):
                line += [3 * s + near[x - 1] + 1 >> 2 if x else s, 3 * s + near[x + 1] + 2 >> 2 if x + 1 < p.width else s]
            out.append(line)
        else:
            out.append([near[x * p.h // reader.h] for x in range(reader.width)])
    return out


def byte(v):
    return max(0, min(255, v))


def to_rgb(y, cb, cr):
    cb, cr = cb - 128, cr - 128
    return (byte(y + (91881 * cr + 32768 >> 16)), byte(y + (-22554 * cb - 46802 * cr + 32768 >> 16)), byte(y + (116130 * cb + 32768 >> 16)))


def read(data):
    """Gives (width, height, layout, rows); a row is a list of tuples of 16
    bits a sample, as png_reference.lay_out takes them."""
    for i, want in enumerate(b"\xff\xd8\xff"):
        if i >= len(data):
            raise Bad("Truncated")
        if data[i] != want:
            raise Bad("NotThisFormat")
    r = Reader(data)
    at = r.segments(2)
    if at is None:
        raise Bad("Corrupt")
    whole = False
    while at is not None:
        if whole:
            raise Bad("Corrupt")
        after = r.scan(at)
        whole = not r.progressive and all(p.state[0] is not None for p in r.parts) and data[at + 2] == len(r.parts)
        at = r.segments(after)
    if any(p.state[0] is None for p in r.parts):
        raise Bad("Corrupt")
    planes = [enlarge(p, r) for p in r.parts]
    if len(planes) == 1:
        return r.width, r.height, "Gray8", [[(v * 257,) for v in row[:r.width]] for row in planes[0]]
    ids = bytes(p.id for p in r.parts)
    if len(planes) == 3:
        differences = r.jfif or (r.adobe != 0 if r.adobe is not None else ids != b"RGB")
    else:
        differences = bool(r.adobe)
    rows = []
    for lines in zip(*planes):
        row = []
        for x in range(r.width):
            v = [line[x] for line in lines]
            rgb = to_rgb(*v[:3]) if differences else tuple(v[:3])
            if len(v) == 4:
                # The transform of YCCK gives the opposite of the inks; Adobe
                # writes the opposite of all four.
                inks = [255 - c for c in rgb] if differences else list(rgb)
                k = v[3]
                if r.adobe is not None:
                    inks, k = [255 - c for c in inks], 255 - k
                rgb = tuple(((255 - c) * (255 - k) + 127) // 255 for c in inks)
            row.append(tuple(c * 257 for c in rgb))
        rows.append(row)
    return r.width, r.height, "Rgb8", rows


# ---- writing ----------------------------------------------------------------

def segment(kind, body):
    return bytes([255, kind]) + (len(body) + 2).to_bytes(2, "big") + bytes(body)


def code_lengths(symbols, weights):
    """A Huffman code of at most 16 bits that does not use the one of ones."""
    heap = [(w, i, [s]) for i, (s, w) in enumerate(zip(symbols, weights))] + [(0, -1, [None])]
    heapq.heapify(heap)
    lengths, n = {s: 0 for s in [*symbols, None]}, len(heap)
    while len(heap) > 1:
        a, b = heapq.heappop(heap), heapq.heappop(heap)
        for s in a[2] + b[2]:
            lengths[s] += 1
        n += 1
        heapq.heappush(heap, (a[0] + b[0], n, a[2] + b[2]))
    counts = [0] * 70
    for v in lengths.values():
        counts[v] += 1
    for i in range(69, 16, -1):  # (figure K.3 of T.81)
        while counts[i]:
            j = i - 2
            while not counts[j]:
                j -= 1
            counts[i] -= 2
            counts[i - 1] += 1
            counts[j + 1] += 2
            counts[j] -= 1
    counts[max(i for i in range(17) if counts[i])] -= 1
    order = sorted(symbols, key=lambda s: (lengths[s], s))
    return counts[1:17], order


class Writer:
    """A scan as symbols, so that the codes can be made for them."""

    def __init__(self):
        self.items = []  # (table, symbol) or (None, bits, size), or a restart

    def symbol(self, table, symbol):
        self.items.append((table, symbol))

    def bits(self, value, size):
        if size:
            self.items.append((None, value & (1 << size) - 1, size))

    def number(self, v):
        size = abs(v).bit_length()
        self.bits(v if v >= 0 else v - 1, size)

    def finish(self, codes):
        out, word, n = bytearray(), 0, 0

        def flush():
            nonlocal word, n
            if n % 8:
                pad = 8 - n % 8
                word, n = word << pad | (1 << pad) - 1, n + pad
            out.extend(word.to_bytes(n // 8, "big").replace(b"\xff", b"\xff\0"))
            word = n = 0
        restarts = 0
        for item in self.items:
            if item == "restart":
                flush()
                out.extend([255, 0xd0 + restarts % 8])
                restarts += 1
                continue
            value, size = codes[item[0]][item[1]] if item[0] is not None else item[1:]
            word, n = word << size | value, n + size
        flush()
        return bytes(out)


def write(width, height, parts, quant, scans, progressive=False, interval=0, ahead=b"", weigh=None, wide=False, sof=None):
    """`parts` are (id, h, v, table, blocks) with every block of every unit in
    the order of the zigzag; `scans` are (parts, from, to, high, low). `weigh`
    changes how often a symbol is said to be there."""
    out = bytearray(b"\xff\xd8" + ahead)
    for which, steps in quant.items():
        out += segment(0xdb, [wide << 4 | which] + [b for s in steps for b in (divmod(s, 256) if wide else [s])])
    alone = len(parts) == 1
    hs, vs = max(p[1] for p in parts), max(p[2] for p in parts)
    if alone:
        hs = vs = 1
    out += segment(sof if sof is not None else 0xc2 if progressive else 0xc0,
                   [8, height >> 8, height & 255, width >> 8, width & 255, len(parts)] + [b for p in parts for b in (p[0], p[1] << 4 | p[2], p[3])])
    if interval:
        out += segment(0xdd, interval.to_bytes(2, "big"))
    columns, rows = -(-width // (8 * hs)), -(-height // (8 * vs))
    for chosen, start, end, high, low in scans:
        w = Writer()
        info = [(parts[i][1], parts[i][2], parts[i][4]) if not alone else (1, 1, parts[i][4]) for i in chosen]
        if len(chosen) == 1:
            h, v, blocks = info[0]
            units = [[(0, blocks[y * columns * h + x])] for y in range(-(-(-(-height * v // vs)) // 8)) for x in range(-(-(-(-width * h // hs)) // 8))]
        else:
            units = [[(i, blocks[(y * v + b) * columns * h + x * h + a]) for i, (h, v, blocks) in enumerate(info) for b in range(v) for a in range(h)]
                     for y in range(rows) for x in range(columns)]
        before, run, waiting = [0] * len(chosen), 0, []

        def end_run():
            nonlocal run, waiting
            if run:
                size = run.bit_length() - 1
                w.symbol((1, min(1, chosen[0])), size << 4)
                w.bits(run, size)
                for bit in waiting:
                    w.bits(bit, 1)
            run, waiting = 0, []
        for u, unit in enumerate(units):
            if interval and u and u % interval == 0:
                end_run()
                w.items.append("restart")
                before = [0] * len(chosen)
            for i, block in unit:
                t = min(1, chosen[i])
                if start == 0:
                    if high:
                        w.bits(block[0] >> low, 1)
                    else:
                        v = block[0] >> low
                        w.symbol((0, t), abs(v - before[i]).bit_length())
                        w.number(v - before[i])
                        before[i] = v
                if end == 0:
                    continue
                values = [0 if k == 0 else abs(c) >> low for k, c in enumerate(block)]
                zeros, bits = 0, []
                last = max((k for k in range(max(1, start), end + 1) if values[k] == 1), default=0)
                for k in range(max(1, start), end + 1):
                    if values[k] == 0:
                        zeros += 1
                        continue
                    while zeros > 15 and (not high or k <= last):
                        end_run()
                        w.symbol((1, t), 0xf0)
                        for bit in bits:
                            w.bits(bit, 1)
                        zeros, bits = zeros - 16, []
                    if high and values[k] > 1:
                        bits.append(values[k] & 1)
                        continue
                    end_run()
                    size = values[k].bit_length()
                    w.symbol((1, t), zeros << 4 | size)
                    w.number(values[k] if block[k] > 0 else -values[k])
                    for bit in bits:
                        w.bits(bit, 1)
                    zeros, bits = 0, []
                if zeros or bits:
                    if progressive:
                        run, waiting = run + 1, waiting + bits
                        if run == 32767:
                            end_run()
                    else:
                        w.symbol((1, t), 0)
        end_run()
        codes = {}
        for table in sorted({i[0] for i in w.items if i != "restart" and i[0] is not None} | {(1, min(1, i)) for i in chosen if end > 0}):
            often = {}
            for item in w.items:
                if item[0] == table:
                    often[item[1]] = often.get(item[1], 0) + 1
            often = often or {0: 1}
            symbols = sorted(often)
            counts, order = code_lengths(symbols, [weigh(s, often[s]) if weigh else often[s] for s in symbols])
            out += segment(0xc4, [table[0] << 4 | table[1], *counts, *order])
            code, n, codes[table] = 0, 0, {}
            for length in range(1, 17):
                for _ in range(counts[length - 1]):
                    codes[table][order[n]] = (code, length)
                    code, n = code + 1, n + 1
                code <<= 1
        out += segment(0xda, [len(chosen)] + [b for i in chosen for b in (parts[i][0], min(1, i) * 17)] + [start, end, high << 4 | low])
        out += w.finish(codes)
    return bytes(out + b"\xff\xd9")
