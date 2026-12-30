"""webp_reference.py: WebP files made from chance, and a small reader of the
lossless kind, for webp_ops.py.

The files are not pictures that were encoded: the headers, the codes, the
transforms and the tokens (or, for a lossy file, the bytes behind its first
header fields) are drawn, so that they use all that RFC 9649 and RFC 6386
allow and not what one encoder writes. The reader follows RFC 9649 one bit
and one pixel at a time and shares nothing with the library. For the lossy
kind there is no reader here: webps/drawn.txt has what libwebp gives.
"""
import heapq


class Bad(Exception):
    """A file the library has to refuse; the text is its error."""


class Chance:
    """The same numbers with every Python."""

    def __init__(self, seed):
        self.state = seed * 2654435761 % (1 << 64) + 1

    def bits(self, n):
        self.state = (self.state * 6364136223846793005 + 1442695040888963407) % (1 << 64)
        return (self.state >> 24) % (1 << n)

    def below(self, n):
        return self.bits(40) * n >> 40

    def between(self, a, b):
        return a + self.below(b - a + 1)

    def one_of(self, values):
        return values[self.below(len(values))]

    def is_so(self, part):
        return self.bits(20) < part * (1 << 20)

    def bytes(self, n):
        return bytes(self.bits(8) for _ in range(n))


def chunk(name, data):
    return name + len(data).to_bytes(4, "little") + data + bytes(len(data) & 1)


def container(*chunks):
    body = b"WEBP" + b"".join(chunks)
    return b"RIFF" + len(body).to_bytes(4, "little") + body


def extended(width, height, flags=0):
    return chunk(b"VP8X", bytes([flags, 0, 0, 0]) + (width - 1).to_bytes(3, "little") + (height - 1).to_bytes(3, "little"))


# ---- VP8L: both ways --------------------------------------------------------

LENGTH_ORDER = [17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]
PREDICT, COLOUR, GREEN, INDEX = range(4)


# The places near a pixel, to the left and above
# (RFC 9649, section 5.2.2).
NEAR = [(0, 1), (1, 0), (1, 1), (-1, 1), (0, 2), (2, 0), (1, 2), (-1, 2), (2, 1), (-2, 1), (2, 2), (-2, 2), (0, 3), (3, 0),
        (1, 3), (-1, 3), (3, 1), (-3, 1), (2, 3), (-2, 3), (3, 2), (-3, 2), (0, 4), (4, 0), (1, 4), (-1, 4), (4, 1), (-4, 1),
        (3, 3), (-3, 3), (2, 4), (-2, 4), (4, 2), (-4, 2), (0, 5), (3, 4), (-3, 4), (4, 3), (-4, 3), (5, 0), (1, 5), (-1, 5),
        (5, 1), (-5, 1), (2, 5), (-2, 5), (5, 2), (-5, 2), (4, 4), (-4, 4), (3, 5), (-3, 5), (5, 3), (-5, 3), (0, 6), (6, 0),
        (1, 6), (-1, 6), (6, 1), (-6, 1), (2, 6), (-2, 6), (6, 2), (-6, 2), (4, 5), (-4, 5), (5, 4), (-5, 4), (3, 6), (-3, 6),
        (6, 3), (-6, 3), (0, 7), (7, 0), (1, 7), (-1, 7), (5, 5), (-5, 5), (7, 1), (-7, 1), (4, 6), (-4, 6), (6, 4), (-6, 4),
        (2, 7), (-2, 7), (7, 2), (-7, 2), (3, 7), (-3, 7), (7, 3), (-7, 3), (5, 6), (-5, 6), (6, 5), (-6, 5), (8, 0), (4, 7),
        (-4, 7), (7, 4), (-7, 4), (8, 1), (8, 2), (6, 6), (-6, 6), (8, 3), (5, 7), (-5, 7), (7, 5), (-7, 5), (8, 4), (6, 7),
        (-6, 7), (7, 6), (-7, 6), (8, 5), (7, 7), (-7, 7), (8, 6), (8, 7)]


def back_of(number, width):
    if number > 120:
        return number - 120
    x, y = NEAR[number - 1]
    return max(1, y * width + x)


def tiles(size, bits):
    return -(-size >> bits)


def codes_of(lengths):
    """{(length, code)}: symbol. None when the codes do not fill the space."""
    used = [(n, s) for s, n in enumerate(lengths) if n]
    if len(used) == 1:
        return {(0, 0): used[0][1]}
    if sum(1 << 15 - n for n, _ in used) != 1 << 15:
        return None
    code, before, out = 0, 0, {}
    for n, s in sorted(used):
        code <<= n - before
        out[n, code] = s
        code, before = code + 1, n
    return out


# ---- VP8L: reading ----------------------------------------------------------

class Bits:
    def __init__(self, data):
        self.data, self.at = data, 0

    def take(self, n):
        value = 0
        for i in range(n):
            if self.at >= 8 * len(self.data):
                raise Bad("Truncated|Corrupt")
            value |= (self.data[self.at >> 3] >> (self.at & 7) & 1) << i
            self.at += 1
        return value

    def symbol(self, codes):
        length = code = 0
        while (length, code) not in codes:
            length, code = length + 1, code << 1 | self.take(1)
        return codes[length, code]

    def measure(self, symbol):
        if symbol < 4:
            return symbol + 1
        more = symbol - 2 >> 1
        return (2 + (symbol & 1) << more) + self.take(more) + 1


def read_lengths(bits, count):
    lengths = [0] * count
    if bits.take(1):
        two, wide = bits.take(1), bits.take(1)
        for s in [bits.take(8 if wide else 1)] + [bits.take(8) for _ in range(two)]:
            if s >= count:
                raise Bad("Corrupt")
            lengths[s] = 1
        return lengths
    own = [0] * 19
    for i in range(bits.take(4) + 4):
        own[LENGTH_ORDER[i]] = bits.take(3)
    codes = codes_of(own)
    if not codes:
        raise Bad("Corrupt")
    left = count
    if bits.take(1):
        left = 2 + bits.take(2 + 2 * bits.take(3))
        if left > count:
            raise Bad("Corrupt")
    at, before = 0, 8
    while at < count and left:
        left -= 1
        s = bits.symbol(codes)
        if s < 16:
            lengths[at] = s
            at += 1
            before = s or before
            continue
        again = 3 + bits.take({16: 2, 17: 3, 18: 7}[s]) + (8 if s == 18 else 0)
        if at + again > count:
            raise Bad("Corrupt")
        lengths[at:at + again] = [before if s == 16 else 0] * again
        at += again
    return lengths


def read_words(bits, width, height, outer=False):
    cache_bits = 0
    if bits.take(1):
        cache_bits = bits.take(4)
        if not 1 <= cache_bits <= 11:
            raise Bad("Corrupt")
    side, group_of = 30, [0]
    if outer and bits.take(1):
        side = bits.take(3) + 2
        group_of = [w >> 8 & 0xffff for w in read_words(bits, tiles(width, side), tiles(height, side))]
    groups = []
    for _ in range(max(group_of) + 1):
        group = []
        for count in (280 + (1 << cache_bits if cache_bits else 0), 256, 256, 256, 40):
            codes = codes_of(read_lengths(bits, count))
            if not codes:
                raise Bad("Corrupt")
            group.append(codes)
        groups.append(group)
    words, cache = [], [0] * (1 << cache_bits)

    def put(word):
        words.append(word)
        cache[(word * 0x1e35a7bd & 0xffffffff) >> 32 - cache_bits if cache_bits else 0] = word
    while len(words) < width * height:
        x, y = len(words) % width, len(words) // width
        green, red, blue, alpha, far = groups[group_of[(y >> side) * tiles(width, side) + (x >> side)]]
        s = bits.symbol(green)
        if s < 256:
            r, b = bits.symbol(red), bits.symbol(blue)
            put(bits.symbol(alpha) << 24 | r << 16 | s << 8 | b)
        elif s < 280:
            length = bits.measure(s - 256)
            back = back_of(bits.measure(bits.symbol(far)), width)
            if back > len(words) or length > width * height - len(words):
                raise Bad("Corrupt")
            for _ in range(length):
                put(words[-back])
        else:
            put(cache[s - 280])
    return words


def four(word):
    return [word >> 24, word >> 16 & 255, word >> 8 & 255, word & 255]


def one(parts):
    a, r, g, b = (v & 255 for v in parts)
    return a << 24 | r << 16 | g << 8 | b


def add(a, b):
    return one(x + y for x, y in zip(four(a), four(b)))


def limited(v):
    return max(0, min(255, v))


def guess(mode, left, top, right, corner):
    def mean(a, b):
        return one(x + y >> 1 for x, y in zip(four(a), four(b)))
    if mode == 11:
        by_left = sum(abs(t - c) for t, c in zip(four(top), four(corner)))
        by_top = sum(abs(l - c) for l, c in zip(four(left), four(corner)))
        return left if by_left < by_top else top
    if mode == 12:
        return one(limited(l + t - c) for l, t, c in zip(four(left), four(top), four(corner)))
    if mode == 13:
        return one(limited(m + int((m - c) / 2)) for m, c in zip(four(mean(left, top)), four(corner)))
    return {1: left, 2: top, 3: right, 4: corner, 5: mean(mean(left, right), top), 6: mean(left, corner),
            7: mean(left, top), 8: mean(corner, top), 9: mean(top, right),
            10: mean(mean(left, corner), mean(top, right))}.get(mode, 0xff000000)


def signed(v):
    return (v & 255 ^ 128) - 128


def undo(kind, side, data, words, width, height):
    if kind == INDEX:
        out = []
        for y in range(height):
            for x in range(width):
                word = words[y * tiles(width, side) + (x >> side)]
                each = 8 >> side
                index = (word >> 8 & 255) >> each * (x & (1 << side) - 1) & (1 << each) - 1
                out.append(data[index] if index < len(data) else 0)
        return out
    out = []
    for i, word in enumerate(words):
        x, y = i % width, i // width
        if kind == GREEN:
            green = word >> 8 & 255
            out.append(add(word, green << 16 | green))
            continue
        tile = data[(y >> side) * tiles(width, side) + (x >> side)]
        if kind == COLOUR:
            a, r, g, b = four(word)
            r = r + (signed(tile) * signed(g) >> 5) & 255
            b += (signed(tile >> 8) * signed(g) >> 5) + (signed(tile >> 16) * signed(r) >> 5)
            out.append(one([a, r, g, b]))
        elif i == 0:
            out.append(add(word, 0xff000000))
        elif y == 0:
            out.append(add(word, out[i - 1]))
        elif x == 0:
            out.append(add(word, out[i - width]))
        else:
            out.append(add(word, guess(tile >> 8 & 15, out[i - 1], out[i - width], out[i - width + 1], out[i - width - 1])))
    return out


def read_picture(data, width, height):
    """The pixels of VP8L data behind its header, as 0xAARRGGBB."""
    bits, steps, packed = Bits(data), [], width
    while bits.take(1):
        kind = bits.take(2)
        if kind in [s[0] for s in steps]:
            raise Bad("Corrupt")
        if kind == INDEX:
            count = bits.take(8) + 1
            side = 3 if count <= 2 else 2 if count <= 4 else 1 if count <= 16 else 0
            colours = read_words(bits, count, 1)
            for i in range(1, count):
                colours[i] = add(colours[i], colours[i - 1])
            steps.append((kind, side, colours, packed))
            packed = tiles(packed, side)
        elif kind == GREEN:
            steps.append((kind, 0, [], packed))
        else:
            side = bits.take(3) + 2
            steps.append((kind, side, read_words(bits, tiles(packed, side), tiles(height, side)), packed))
    words = read_words(bits, packed, height, True)
    for kind, side, more, wide in steps[::-1]:
        words = undo(kind, side, more, words, wide, height)
    return words


def read(data):
    """(width, height, layout, rows) of a file of the lossless kind; the
    rows have the alpha also when the layout has none."""
    size = 8 + int.from_bytes(data[4:8], "little")
    if data[:4] != b"RIFF"[:len(data)] or data[8:12] != b"WEBP"[:max(0, len(data) - 8)]:
        raise Bad("NotThisFormat|Truncated")
    if size > len(data) or len(data) < 20:
        raise Bad("Truncated|Corrupt")
    at, canvas = 12, None
    while True:
        if at + 8 > size:
            raise Bad("Corrupt")
        name, length = data[at:at + 4], int.from_bytes(data[at + 4:at + 8], "little")
        body = data[at + 8:at + 8 + length]
        if at + 8 + length > size:
            raise Bad("Corrupt")
        if name == b"VP8L":
            break
        if name == b"VP8 " or at == 12 and (name != b"VP8X" or length != 10):
            raise Bad("Corrupt")
        if at == 12:
            if body[0] & 2:
                raise Bad("Unsupported")
            canvas = tuple(int.from_bytes(body[i:i + 3], "little") + 1 for i in (4, 7))
        at += 8 + length + (length & 1)
    head = int.from_bytes(body[1:5], "little")
    if length < 5 or body[0] != 0x2f or head >> 29:
        raise Bad("Corrupt")
    width, height, alpha = (head & 0x3fff) + 1, (head >> 14 & 0x3fff) + 1, head >> 28 & 1
    if canvas not in (None, (width, height)):
        raise Bad("Corrupt")
    if width * height > 1000000:
        raise Bad("TooLarge")
    words = read_picture(body[5:], width, height)
    rows = []
    for y in range(height):
        rows.append([tuple(257 * v for v in four(w)[1:] + [w >> 24]) for w in words[y * width:(y + 1) * width]])
    return width, height, "Rgba8" if alpha else "Rgb8", rows


# ---- VP8L: drawing a file ---------------------------------------------------

class Writer:
    def __init__(self):
        self.value = self.count = 0
        self.parts = []

    def add(self, value, n):
        self.value |= value << self.count
        self.count += n
        while self.count >= 8:
            self.parts.append(self.value & 255)
            self.value >>= 8
            self.count -= 8

    def code(self, code):
        length, bits = code
        for i in range(length):
            self.add(bits >> length - 1 - i & 1, 1)

    def finish(self):
        return bytes(self.parts) + (bytes([self.value]) if self.count else b"")


def drawn_lengths(c, used, count, limit):
    """Lengths of a full code for the symbols `used`, not made for a purpose."""
    lengths = [0] * count
    if len(used) == 1:
        lengths[used[0]] = c.between(1, min(limit, 7))
        return lengths
    steep = c.one_of([1, 1, 2, 3])
    while True:
        heap = [(steep ** c.below(12) + c.below(3), [s]) for s in used]
        depth = dict.fromkeys(used, 0)
        heapq.heapify(heap)
        while len(heap) > 1:
            (a, left), (b, right) = heapq.heappop(heap), heapq.heappop(heap)
            for s in left + right:
                depth[s] += 1
            heapq.heappush(heap, (a + b, left + right))
        if max(depth.values()) <= limit:
            break
        steep = 1
    for s, n in depth.items():
        lengths[s] = n
    return lengths


def write_lengths(c, w, lengths):
    used = [s for s, n in enumerate(lengths) if n]
    if len(used) <= 2 and used[-1] < 256 and (len(used) == 2 and lengths[used[0]] == lengths[used[1]] == 1 or len(used) == 1) and c.is_so(0.7):
        w.add(1, 1)
        w.add(len(used) - 1, 1)
        wide = used[0] > 1 or c.is_so(0.3)
        w.add(wide, 1)
        w.add(used[0], 8 if wide else 1)
        if len(used) == 2:
            w.add(used[1], 8)
        return
    steps, at, before = [], 0, 8
    end = used[-1] + 1 if c.is_so(0.5) else len(lengths)
    while at < end:
        same = 1
        while at + same < end and lengths[at + same] == lengths[at]:
            same += 1
        n = lengths[at]
        if n == 0 and same >= 3 and c.is_so(0.9):
            part = min(same, 138 if same >= 11 else 10)
            steps.append((18, part - 11, 7) if part >= 11 else (17, part - 3, 3))
        elif n == before and same >= 3 and c.is_so(0.9):
            part = c.between(3, min(same, 6))
            steps.append((16, part - 3, 2))
        else:
            part = 1
            steps.append((n, 0, 0))
            before = n or before
        at += part
    own = drawn_lengths(c, sorted({s[0] for s in steps}), 19, 7)
    w.add(0, 1)
    shown = max(4, 1 + max(LENGTH_ORDER.index(s) for s, n in enumerate(own) if n))
    w.add(shown - 4, 4)
    for s in LENGTH_ORDER[:shown]:
        w.add(own[s], 3)
    if end < len(lengths) and len(steps) >= 2:
        n = c.one_of([k for k in range(8) if len(steps) - 2 < 1 << 2 + 2 * k])
        w.add(1, 1)
        w.add(n, 3)
        w.add(len(steps) - 2, 2 + 2 * n)
    else:
        w.add(0, 1)
        if end < len(lengths):
            return False  # (without their number the steps have to go to the end)
    codes = {s: k for k, s in codes_of(own).items()}
    for s, more, n in steps:
        w.code(codes[s])
        w.add(more, n)
    return True


def split(v):
    """The symbol of a length or the number of a distance and its bits."""
    if v <= 4:
        return v - 1, 0, 0
    high = (v - 1).bit_length() - 1
    return 2 * high + (v - 1 >> high - 1 & 1), v - 1 & (1 << high - 1) - 1, high - 1


def draw_words(c, w, width, height, outer=False, word=None, flat=False):
    """One picture with its codes; `word` draws a pixel."""
    cache_bits = c.one_of([0, 0, c.between(1, 11)]) if width * height > 1 else 0
    w.add(1 if cache_bits else 0, 1)
    if cache_bits:
        w.add(cache_bits, 4)
    side, group_of, groups = 30, [0], 1
    if outer:
        many = width * height > 16 and c.is_so(0.5)
        w.add(many, 1)
        if many:
            side = c.between(2, 5)
            across, down, groups = tiles(width, side), tiles(height, side), c.one_of([1, 2, 5])
            w.add(side - 2, 3)
            group_of = draw_words(c, w, across, down, word=lambda: c.below(groups) << 8 | (0 if c.is_so(0.8) else c.bits(8) << 24 | c.bits(8)))
            group_of = [v >> 8 & 0xffff for v in group_of]
            groups = max(group_of) + 1
    if word is None:
        fixed = c.bits(32) if c.is_so(0.5) else 0xff000000
        some = [c.bits(32) for _ in range(c.one_of([1, 2, 4, 30]))]
        kind = c.below(4)

        def word():
            if flat or kind == 0:
                return fixed & 0xffff00ff | c.below(c.one_of([2, 16, 256])) << 8
            return [c.one_of(some), c.bits(32), 0xff000000 | c.bits(3) * 0x10101][kind - 1]
    tokens, at, words_drawn = [], 0, []
    copies = c.one_of([0, 0.05, 0.3])
    while at < width * height:
        group = group_of[(at // width >> side) * tiles(width, side) + (at % width >> side)]
        if at and c.is_so(copies):
            length = min(width * height - at, c.one_of([1, 2, 3, 7, c.between(1, 60), c.between(1, 4096)]))
            number = c.between(1, 120)
            if back_of(number, width) > at or c.is_so(0.4):
                number = 120 + c.one_of([1, c.between(1, at), at])
            tokens.append((group, length, number))
            at += length
        elif cache_bits and c.is_so(0.3):
            tokens.append((group, -1, c.bits(cache_bits)))
            at += 1
        else:
            words_drawn.append(word())
            tokens.append((group, 0, words_drawn[-1]))
            at += 1
    counts = (280 + (1 << cache_bits if cache_bits else 0), 256, 256, 256, 40)
    used = [[set() for _ in counts] for _ in range(groups)]
    for group, how, value in tokens:
        own = used[group]
        if how == 0:
            a, r, g, b = four(value)
            for k, v in enumerate((g, r, b, a)):
                own[k].add(v)
        elif how < 0:
            own[0].add(280 + value)
        else:
            own[0].add(256 + split(how)[0])
            own[4].add(split(value)[0])
    codes = []
    for own in used:
        codes.append([])
        for k, count in enumerate(counts):
            symbols = sorted(own[k]) or [c.below(count)]
            if c.is_so(0.2) and len(symbols) > 1:
                symbols = sorted(set(symbols) | {c.below(count) for _ in range(c.one_of([1, 20]))})
            lengths = drawn_lengths(c, symbols, count, 15)
            while True:
                state = w.value, w.count, len(w.parts)
                if write_lengths(c, w, lengths) is not False:
                    break
                w.value, w.count = state[:2]
                del w.parts[state[2]:]
            codes[-1].append({s: k for k, s in codes_of(lengths).items()})
    for group, how, value in tokens:
        green, red, blue, alpha, far = codes[group]
        if how == 0:
            a, r, g, b = four(value)
            for code in (green[g], red[r], blue[b], alpha[a]):
                w.code(code)
        elif how < 0:
            w.code(green[280 + value])
        else:
            for code, v in ((green, how), (far, value)):
                s, more, n = split(v)
                w.code(code[s + (256 if code is green else 0)])
                w.add(more, n)
    if width * height == len(words_drawn):
        return words_drawn
    # (a map of groups with copies: what it says is asked of the reader)
    out, cache = [], [0] * (1 << cache_bits)
    for group, how, value in tokens:
        for _ in range(max(1, how)):
            v = value if how == 0 else cache[value] if how < 0 else out[-back_of(value, width)]
            out.append(v)
            cache[(v * 0x1e35a7bd & 0xffffffff) >> 32 - cache_bits if cache_bits else 0] = v
    return out


def draw_lossless(c, width, height, kinds=None):
    """VP8L data behind its header."""
    w, packed, flat = Writer(), width, False
    if kinds is None:
        kinds = [k for k in range(4) if c.is_so(0.4)] if c.is_so(0.7) else [INDEX]
    order = sorted(kinds, key=lambda k: c.bits(20))
    for kind in order:
        w.add(1 | kind << 1, 3)
        if kind == INDEX:
            count = c.one_of([1, 2, 3, 4, 5, 16, 17, 100, 256])
            w.add(count - 1, 8)
            draw_words(c, w, count, 1)
            packed = tiles(packed, 3 if count <= 2 else 2 if count <= 4 else 1 if count <= 16 else 0)
            flat = c.is_so(0.8)
        elif kind != GREEN:
            side = c.between(2, c.one_of([3, 5, 9]))
            w.add(side - 2, 3)
            draw_words(c, w, tiles(packed, side), tiles(height, side), word=(lambda: c.below(16) << 8) if c.is_so(0.8) else None)
    w.add(0, 1)
    draw_words(c, w, packed, height, True, flat=flat)
    return w.finish()


def lossless(c, width, height, kinds=None):
    head = width - 1 | height - 1 << 14 | c.bits(1) << 28
    return b"\x2f" + head.to_bytes(4, "little") + draw_lossless(c, width, height, kinds)


# ---- VP8: drawing a file ----------------------------------------------------

class Fields:
    """The start of arithmetic data: bits that are 0 and 1 equally often."""

    def __init__(self):
        self.low, self.range, self.count = 0, 255, 8

    def add(self, value, n):
        for i in range(n - 1, -1, -1):
            split = 1 + ((self.range - 1) * 128 >> 8)
            if value >> i & 1:
                self.low, self.range = self.low + split, self.range - split
            else:
                self.range = split
            while self.range < 128:
                self.low, self.range, self.count = self.low << 1, self.range << 1, self.count + 1

    def maybe(self, c, n, part=0.5):
        """A number with its sign behind a flag."""
        there = c.is_so(part)
        self.add(there, 1)
        if there:
            self.add(c.bits(n + 1), n + 1)

    def finish(self, c, tail):
        """All data that begins with these bits is right; one of it."""
        value, count = self.low + c.below(self.range), self.count
        while count % 8:
            value, count = value << 1 | c.bits(1), count + 1
        return value.to_bytes(count // 8, "big") + tail


def tail(c, n):
    """Any bytes are the data of some picture, but the first is not 255."""
    return bytes([c.below(255)]) + any_bytes(c, n)


def any_bytes(c, n):
    kind = c.below(4)
    if kind < 3:
        return c.bytes(n)
    # Long rows of the same symbols: numbers that are large, or none.
    out = b""
    while len(out) < n:
        out += c.one_of([bytes(c.between(1, 40)), b"\xff" * c.between(1, 40), c.bytes(c.between(1, 60))])
    return out


def lossy(c, width, height, version=None):
    f = Fields()
    f.add(c.bits(2), 2)
    segmented = c.is_so(0.5)
    f.add(segmented, 1)
    if segmented:
        mapped, said = c.is_so(0.8), c.is_so(0.8)
        f.add(mapped, 1)
        f.add(said, 1)
        if said:
            f.add(c.bits(1), 1)
            for n in (7, 7, 7, 7, 6, 6, 6, 6):
                f.maybe(c, n)
        if mapped:
            for _ in range(3):
                there = c.is_so(0.7)
                f.add(there, 1)
                if there:
                    f.add(c.bits(8), 8)
    f.add(c.bits(1), 1)
    f.add(c.one_of([0, c.bits(6), c.bits(6), 63]), 6)
    f.add(c.one_of([0, c.bits(3)]), 3)
    changes = c.is_so(0.4)
    f.add(changes, 1)
    if changes:
        f.add(1, 1)
        for _ in range(8):
            f.maybe(c, 6)
    parts = c.below(4)
    f.add(parts, 2)
    f.add(c.one_of([0, 5, 40, c.bits(7), 127]), 7)
    for _ in range(5):
        f.maybe(c, 4, 0.3)
    blocks = tiles(width, 4) * tiles(height, 4)
    first = f.finish(c, any_bytes(c, 400 + 40 * blocks))
    later = [tail(c, 200 + 1000 * tiles(width, 4) * (-(-tiles(height, 4) >> parts))) for _ in range(1 << parts)]
    tag = len(first) << 5 | 16 | (c.below(4) if version is None else version) << 1
    head = tag.to_bytes(3, "little") + b"\x9d\x01\x2a" + (width | c.bits(2) << 14).to_bytes(2, "little") + (height | c.bits(2) << 14).to_bytes(2, "little")
    return head + first + b"".join(len(p).to_bytes(3, "little") for p in later[:-1]) + b"".join(later)


def alpha(c, width, height):
    """The data of an ALPH chunk."""
    packed = c.is_so(0.5)
    head = packed | c.below(4) << 2 | c.below(2) << 4
    if packed:
        return bytes([head]) + draw_lossless(c, width, height)
    return bytes([head]) + (c.bytes(width * height) if c.is_so(0.7) else bytes([c.bits(8)]) * (width * height))


def drawn(kind, seed):
    """One file: its pixels are a matter of `kind` and `seed` alone."""
    c = Chance(seed * 3 + ("lossy", "alpha", "lossless").index(kind))
    sizes = [1, 2, 3, 7, 8, 9, 15, 16, 17, 18, 31, 32, 33, 34, 47, 49, 64, 65]
    width, height = c.one_of(sizes), c.one_of(sizes[:-4])
    if kind == "lossless":
        return container(chunk(b"VP8L", lossless(c, width, height)))
    picture = chunk(b"VP8 ", lossy(c, width, height))
    if kind == "lossy":
        return container(picture)
    return container(extended(width, height, 16), chunk(b"ALPH", alpha(c, width, height)), picture)
