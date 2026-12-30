#!/usr/bin/env python3
"""Differential fuzzer for the csv module.

Generates CSV text (regular files, every mix of line ends, quotes in and out
of place, blank lines, comments, escapes, spaces, limits, bytes that are not
UTF-8, and long regular stretches that put all of it at the end of a 64-byte
block or of a 64 KiB piece), reads it with Iron (csv_fuzz_driver.iron) from a
String, a file and a mapped file, and compares every field, the place of every
field and record, and every error with the reference below: a reader that goes
byte by byte and is written from the manual, not from the module.

The reference itself is compared with Python's csv module on the files that
both read the same way. CsvWriter is checked by the driver: what it writes is
read as the same records.

    csv_fuzz.py IRONC OUTDIR SEED [COUNT] [--release] [--valgrind] [--check=MODE]
    csv_fuzz.py --suite IRONC OUTDIR      (the fixed seeds ctest runs)
    csv_fuzz.py --gen SEED                (print one generated case)

Exit status 1 on any difference; the failing cases are kept in OUTDIR/fail/.
"""
import csv
import io
import os
import random
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DRIVER = os.path.join(HERE, 'csv_fuzz_driver.iron')
NONE = 256
TRIM, BLANK, RAGGED, LAX, CRLF = 1, 2, 4, 8, 16
LF, CR = 10, 13


class Case:
    def __init__(self, name, data, delimiter=44, quote=34, escape=NONE, comment=NONE, flags=0,
                 max_field=1 << 24, max_fields=65536, source=0):
        self.name, self.data = name, data
        self.delimiter, self.quote, self.escape, self.comment = delimiter, quote, escape, comment
        self.flags, self.max_field, self.max_fields, self.source = flags, max_field, max_fields, source

    def head(self, length):
        return '%s %d %d %d %d %d %d %d %d %d\n' % (
            self.name, self.delimiter, self.quote, self.escape, self.comment, self.flags,
            self.max_field, self.max_fields, self.source, length)


# ── The reference ────────────────────────────────────────────────────────

class Stop(Exception):
    pass


class Places:
    """The line and the column of an offset; asked in ascending order."""

    def __init__(self, data, start):
        self.data, self.at, self.line, self.line_start = data, start, 1, start

    def text(self, offset):
        d = self.data
        while self.at < offset:
            c = d[self.at]
            self.at += 1
            if c == LF or (c == CR and d[self.at:self.at + 1] != b'\n'):
                self.line += 1
                self.line_start = self.at
        start = self.line_start
        # Between CR and LF the line has not ended, but a column starts anew.
        if self.at and d[self.at - 1] == CR and self.at > start:
            start = self.at
        column = 1 + sum(1 for b in d[start:offset] if b & 0xC0 != 0x80)
        return '%d %d %d' % (offset, self.line, column)


def reference(case):
    """The lines the driver has to print for a case."""
    d, n = case.data, len(case.data)
    delimiter, quote, escape, comment = case.delimiter, case.quote, case.escape, case.comment
    trim, lax = case.flags & TRIM, case.flags & LAX
    space = [c for c in (32, 9) if c != delimiter]
    out = []
    if d[:2] in (b'\xff\xfe', b'\xfe\xff'):
        return ['e Encoding 0 1 1']
    p = 3 if d[:3] == b'\xef\xbb\xbf' else 0
    places = Places(d, p)

    def stop(kind, offset):
        out.append('e %s %s' % (kind, places.text(offset)))
        raise Stop

    def ends(at):
        return at >= n or d[at] in (delimiter, LF, CR)

    expected = None
    try:
        while True:
            while p < n and d[p] == comment:
                while p < n and d[p] not in (LF, CR):
                    p += 1
                p += 2 if d[p:p + 2] == b'\r\n' else 1
            p = min(p, n)
            if p == n:
                out.append('end ' + places.text(n))
                return out
            record, fields = p, []
            while True:
                if len(fields) == case.max_fields:
                    stop('TooLarge max_fields %d' % case.max_fields, record)
                start = p
                while trim and p < n and d[p] in space:
                    p += 1
                value, literal, size = bytearray(), False, None
                if p < n and d[p] == quote:
                    opened = p
                    p += 1
                    while True:
                        if p < n and d[p] == escape and p + 1 < n:
                            value.append(d[p + 1])
                            p += 2
                        elif p >= n or d[p] == escape:
                            stop('UnclosedQuote', opened)
                        elif d[p] != quote:
                            value.append(d[p])
                            p += 1
                        elif p + 1 < n and d[p + 1] == quote:
                            value.append(quote)
                            p += 2
                        else:
                            break
                    size = p - opened - 1
                    p += 1
                    while trim and p < n and d[p] in space:
                        p += 1
                    if not ends(p):
                        if not lax:
                            stop('AfterQuote', p)
                        literal, size = True, None
                        value = bytearray(d[opened:p])
                        begun = opened
                else:
                    begun = p
                if size is None:
                    while not ends(p):
                        if d[p] == escape and not literal:
                            p += 1
                            if p < n:
                                value.append(d[p])
                                p += 1
                            else:
                                value.append(escape)
                            continue
                        if d[p] == quote and not lax:
                            stop('BareQuote', p)
                        value.append(d[p])
                        p += 1
                    size = p - begun
                    if trim:
                        while size > 0 and d[begun + size - 1] in space:
                            size -= 1
                            value.pop()
                if size > case.max_field:
                    stop('TooLarge max_field_bytes %d' % case.max_field, start)
                fields.append((start, bytes(value)))
                if p < n and d[p] == delimiter:
                    p += 1
                    continue
                blank = p == record
                p += 2 if d[p:p + 2] == b'\r\n' else 1
                p = min(p, n)
                break
            if blank and not case.flags & BLANK:
                continue
            if expected is None:
                expected = len(fields)
            if len(fields) != expected and not case.flags & RAGGED:
                out.append('e FieldCount %d %d %s' % (expected, len(fields), places.text(record)))
                continue
            out.append('r %s %s' % (places.text(record), ' '.join('%d:%s' % (s, v.hex()) for s, v in fields)))
    except Stop:
        return out


def python_agrees(case, lines):
    """Whether Python's csv reads the same fields, for a file it reads by the
    same rules: strict, UTF-8, no escape, no comment, no NUL."""
    if (case.flags & ~(RAGGED | CRLF) or case.escape != NONE or case.comment != NONE or case.quote == NONE
            or any(line.startswith('e ') for line in lines) or b'\0' in case.data or case.data[:3] == b'\xef\xbb\xbf'):
        return None
    # Python takes a CR for a line end only before LF or alone, as here, but
    # its reader is given lines and keeps what splits them.
    text = io.StringIO(case.data.decode('latin-1'), newline='')
    rows = [r for r in csv.reader(text, delimiter=chr(case.delimiter), quotechar=chr(case.quote), strict=True) if r]
    mine = [[bytes.fromhex(f.split(':')[1]).decode('latin-1') for f in line.split(' ')[4:]] for line in lines
            if line.startswith('r')]
    return rows == mine


# ── Generation ───────────────────────────────────────────────────────────

WORDS = [b'', b'', b'a', b'1', b'-12.5', b'abc', b'1700000000000', b'two words', b' lead', b'trail ', b'\t',
         'é'.encode(), '中文'.encode(), '\U0001F600'.encode(), b'\xff', b'\0', b'x' * 40, b'y' * 70, b'\xef\xbb\xbf',
         b"it's", b'a\\b', b'#no']


def quoted(rng, case, value):
    q = bytes([case.quote])
    if case.escape != NONE:
        e = bytes([case.escape])
        value = value.replace(e, e + e)
        return q + value.replace(q, rng.choice([e + q, q + q])) + q
    return q + value.replace(q, q + q) + q


def field(rng, case, wild):
    value = rng.choice(WORDS)
    d = bytes([case.delimiter])
    if case.quote == NONE:
        return value.replace(d, b'')
    q = bytes([case.quote])
    if rng.random() < 0.35:
        for _ in range(rng.randint(0, 3)):
            at = rng.randint(0, len(value))
            value = value[:at] + rng.choice([q, q, d, b'\n', b'\r\n', b'\r', b'z']) + value[at:]
        text = quoted(rng, case, value)
        if case.flags & TRIM and rng.random() < 0.3:
            text = rng.choice([b' ', b'\t ', b'']) + text + rng.choice([b' ', b''])
        return text
    if rng.random() < wild:
        return rng.choice([b'a' + q + b'b', q + b'a' + q + b'b', q, q + q + q, q + b'open', q + b'a' + q + b' ',
                           b' ' + q + b'a' + q, b'\\', b'\\' + d, q + b'\\'])
    for c in (case.delimiter, case.quote):
        value = value.replace(bytes([c]), b'')
    return value


def generate(rng, name):
    case = Case(name, b'')
    dialect = rng.random()
    if dialect < 0.3:
        case.delimiter = rng.choice([9, 59, 124, 32])
    if rng.random() < 0.1:
        case.quote = rng.choice([39, NONE])
    if rng.random() < 0.15:
        case.escape = 92
    if rng.random() < 0.15:
        case.comment = 35
    for flag in (TRIM, BLANK, LAX, CRLF):
        if rng.random() < 0.15:
            case.flags |= flag
    if rng.random() < 0.5:
        case.flags |= RAGGED
    if rng.random() < 0.08:
        case.max_field = rng.choice([0, 1, 5, 40, 130, 200])
    if rng.random() < 0.08:
        case.max_fields = rng.choice([1, 2, 3, 8])
    if rng.random() < 0.25:
        case.source = rng.choice([1, 2])
    wild = rng.choice([0, 0, 0.01, 0.1])
    columns = rng.choice([1, 2, 3, 5, 8, 40])
    line_ends = rng.choice([[b'\n'], [b'\r\n'], [b'\r'], [b'\n', b'\r\n', b'\r']])
    d = bytes([case.delimiter])
    out = bytearray()
    if rng.random() < 0.05:
        out += rng.choice([b'\xef\xbb\xbf', b'\xff\xfe', b'\xfe\xff', b'\xef\xbb'])
    # A regular stretch, so that what follows is at any place of a block, and
    # around the end of a piece.
    if rng.random() < 0.5:
        line = d.join([rng.choice([b'ab', b'12', b'q'])] * columns) + line_ends[0]
        size = rng.choice([64, 128, 200, 65536, 65536, 131072])
        if size > 1000 and rng.random() < 0.7:
            size = 64
        out += line * max(0, (size - rng.randint(0, 80)) // len(line))
        if rng.random() < 0.3 and case.quote != NONE:
            out += quoted(rng, case, b'long' * rng.randint(1, 40)) + (d + b'v') * (columns - 1) + line_ends[0]
    for _ in range(rng.choice([0, 1, 2, 5, 20])):
        if rng.random() < 0.08:
            out += rng.choice(line_ends)
        if case.comment != NONE and rng.random() < 0.2:
            out += b'#' + rng.choice([b'', b' a "comment", x', b'"']) + rng.choice(line_ends)
        n = columns
        if rng.random() < 0.05:
            n = rng.randint(1, columns + 2)
        out += d.join(field(rng, case, wild) for _ in range(n)) + rng.choice(line_ends)
    if out and rng.random() < 0.3:
        out = out[:-1]
    if rng.random() < 0.1:
        for _ in range(rng.randint(1, 3)):
            at = rng.randint(max(0, len(out) - 200), len(out))
            out[at:at + rng.randint(0, 2)] = rng.choice([b'"', b',', b'\n', b'\r', b'\\', b' ', b''])
    case.data = bytes(out)
    return case


# ── Running ──────────────────────────────────────────────────────────────

def run(ironc, outdir, seed, count, options):
    os.makedirs(outdir, exist_ok=True)
    binary = os.path.join(outdir, 'driver')
    build = [ironc, 'build'] + options['build'] + [DRIVER, '-o', binary]
    done = subprocess.run(build, capture_output=True, text=True, cwd=outdir)
    if done.returncode != 0:
        print(done.stdout + done.stderr)
        return 1
    rng = random.Random(seed)
    cases = [generate(rng, 'c%d' % i) for i in range(count)]
    with open(os.path.join(outdir, 'cases'), 'wb') as f:
        for case in cases:
            if case.source:
                with open(os.path.join(outdir, case.name + '.csv'), 'wb') as part:
                    part.write(case.data)
                f.write(case.head(0).encode())
            else:
                f.write(case.head(len(case.data)).encode() + case.data)
    command = [binary, outdir]
    if options['valgrind']:
        command = ['valgrind', '--quiet', '--error-exitcode=97', '--leak-check=full'] + command
    done = subprocess.run(command, capture_output=True, text=True)
    got, current = {}, None
    for line in done.stdout.split('\n'):
        if line.startswith('case '):
            current = got.setdefault(line[5:], [])
        elif line and current is not None:
            current.append(line)
    failures = compared = errors = 0
    fail_dir = os.path.join(outdir, 'fail')
    for case in cases:
        want = reference(case)
        errors += any(line.startswith('e ') for line in want)
        same = python_agrees(case, want)
        compared += same is not None
        have = got.get(case.name)
        if have == want and same is not False:
            continue
        failures += 1
        os.makedirs(fail_dir, exist_ok=True)
        with open(os.path.join(fail_dir, 'seed%d_%s.csv' % (seed, case.name)), 'wb') as f:
            f.write(case.data)
        if failures <= 5:
            print('FAIL seed %d, case %s' % (seed, case.head(len(case.data)).strip()))
            if same is False:
                print("  the reference and Python's csv differ")
            for i in range(max(len(want), len(have or []))):
                w = want[i] if i < len(want) else '(nothing)'
                h = have[i] if have and i < len(have) else '(nothing)'
                if w != h:
                    print('  line %d\n    want %s\n    have %s' % (i, w[:300], h[:300]))
                    break
    if done.returncode != 0:
        print('FAIL: the driver ended with %d\n%s' % (done.returncode, done.stderr[-3000:]))
        failures += 1
    print("seed %d: %d cases, %d with an error, %d compared with Python's csv too, %d failures"
          % (seed, count, errors, compared, failures))
    return 1 if failures else 0


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    flags = [a for a in sys.argv[1:] if a.startswith('--')]
    if '--gen' in flags:
        case = generate(random.Random(int(args[0])), 'c0')
        sys.stdout.buffer.write(case.head(len(case.data)).encode() + case.data)
        return 0
    options = {'build': [], 'valgrind': '--valgrind' in flags}
    if '--release' in flags:
        options['build'].append('--release')
    options['build'] += [a.replace('--check', '--borrow-check') for a in flags if a.startswith('--check=')]
    ironc, outdir = os.path.abspath(args[0]), os.path.abspath(args[1])
    if '--suite' in flags:
        status = 0
        for seed, build in ((1, []), (2, ['--release'])):
            options['build'] = build
            status |= run(ironc, outdir, seed, 1500, options)
        return status
    return run(ironc, outdir, int(args[2]), int(args[3]) if len(args) > 3 else 500, options)


if __name__ == '__main__':
    sys.exit(main())
