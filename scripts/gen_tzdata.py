#!/usr/bin/env python3
"""Regenerate the time zone table of the standard library from the IANA
time zone database.

    scripts/gen_tzdata.py --release 2026f            # download that release
    scripts/gen_tzdata.py --tarball tzdata2026f.tar.gz
    scripts/gen_tzdata.py --release 2026f --check    # compare, write nothing

Writes
    src/stdlib/time_zones.iron                       the table `import time` embeds
    tests/integration/time_zones/zone_table.expected  what the test program must print

The zones are the ones the standard library knows (Zone.named, manual
9.6.3): add a name to ZONES to embed another one.

How: the release's source files are compiled with `zic -b slim` (the
reference compiler of the database, part of every libc) and the compiled
files are read here: the transitions the database lists one by one, then
the rule that holds from the last of them on (the POSIX TZ string at the
end of the file). The expected output of the test is computed from the
same compiled files by Python's `zoneinfo`, which shares no code with the
Iron implementation: the offset on each side of every change from 1800 to
2100 and at instants in between, and, for local times around each change,
whether the time exists once, twice or not at all.

Needs: python3 3.9 or later, `zic`, and the network unless --tarball is
given.
"""
import argparse
import datetime
import os
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zoneinfo

ZONES = ["America/New_York", "America/Chicago", "America/Sao_Paulo"]
SOURCES = ["northamerica", "southamerica"]
URL = "https://data.iana.org/time-zones/releases/tzdata%s.tar.gz"

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLE = os.path.join(ROOT, "src", "stdlib", "time_zones.iron")
EXPECTED = os.path.join(ROOT, "tests", "integration", "time_zones", "zone_table.expected")

# The years the expected output covers. The table itself has no end: the
# rule of a zone holds for every later year.
FIRST_YEAR, LAST_YEAR = 1800, 2100


def read_tzif(path):
    """(initial offset, [(instant, offset after)], TZ string) of a TZif file
    of version 2 or later (RFC 8536)."""
    with open(path, "rb") as f:
        data = f.read()

    def header(at):
        magic, version = data[at:at + 4], data[at + 4:at + 5]
        if magic != b"TZif":
            sys.exit("%s: not a TZif file" % path)
        counts = struct.unpack(">6l", data[at + 20:at + 44])
        return version, counts

    version, (isutc, isstd, leap, timecnt, typecnt, charcnt) = header(0)
    if version < b"2":
        sys.exit("%s: TZif version 1 has no 64-bit data" % path)
    # Skip the 32-bit block.
    at = 44 + timecnt * 4 + timecnt + typecnt * 6 + charcnt + leap * 8 + isstd + isutc
    _, (isutc, isstd, leap, timecnt, typecnt, charcnt) = header(at)
    at += 44
    times = struct.unpack(">%dq" % timecnt, data[at:at + timecnt * 8])
    at += timecnt * 8
    idx = data[at:at + timecnt]
    at += timecnt
    offsets = []
    for i in range(typecnt):
        utoff, _isdst, _abbr = struct.unpack(">lBB", data[at + i * 6:at + i * 6 + 6])
        offsets.append(utoff)
    at += typecnt * 6 + charcnt + leap * 12 + isstd + isutc
    if leap:
        sys.exit("%s: built with leap seconds" % path)
    footer = data[at:].decode("ascii")
    if not (footer.startswith("\n") and footer.endswith("\n")):
        sys.exit("%s: no TZ string at the end" % path)
    # RFC 8536: before the first transition the first type holds.
    transitions = [(t, offsets[i]) for t, i in zip(times, idx)]
    return offsets[0], transitions, footer.strip()


def parse_posix_tz(text):
    """A POSIX TZ string as (standard offset, None) or (standard offset,
    (daylight offset, start, end)) with start and end (month, week, weekday,
    seconds of local time). Offsets are seconds east of UTC."""
    pos = 0

    def name():
        nonlocal pos
        if text[pos] == "<":
            pos = text.index(">", pos) + 1
        else:
            while pos < len(text) and text[pos].isalpha():
                pos += 1

    def hms():
        nonlocal pos
        sign = 1
        if pos < len(text) and text[pos] in "+-":
            sign = -1 if text[pos] == "-" else 1
            pos += 1
        parts = []
        while True:
            start = pos
            while pos < len(text) and text[pos].isdigit():
                pos += 1
            parts.append(int(text[start:pos]))
            if pos < len(text) and text[pos] == ":" and len(parts) < 3:
                pos += 1
                continue
            break
        parts += [0] * (3 - len(parts))
        return sign * (parts[0] * 3600 + parts[1] * 60 + parts[2])

    def date():
        nonlocal pos
        if text[pos] != "M":
            sys.exit("TZ string %r: only Mm.w.d dates are supported" % text)
        pos += 1
        end = pos
        while end < len(text) and text[end] not in "/,":
            end += 1
        month, week, weekday = (int(x) for x in text[pos:end].split("."))
        pos = end
        seconds = 7200
        if pos < len(text) and text[pos] == "/":
            pos += 1
            seconds = hms()
        return (month, week, weekday, seconds)

    name()
    std = -hms()
    if pos == len(text):
        return std, None
    name()
    dst = std + 3600
    if pos < len(text) and text[pos] != ",":
        dst = -hms()
    if text[pos] != ",":
        sys.exit("TZ string %r: no rule" % text)
    pos += 1
    start = date()
    if text[pos] != ",":
        sys.exit("TZ string %r: no end of daylight time" % text)
    pos += 1
    end = date()
    if pos != len(text):
        sys.exit("TZ string %r: trailing text" % text)
    return std, (dst, start, end)


def compile_release(args, work):
    """Returns (release, directory of compiled zones)."""
    tarball = args.tarball
    if tarball is None:
        if args.release is None:
            sys.exit("give --release or --tarball")
        tarball = os.path.join(work, "tzdata.tar.gz")
        urllib.request.urlretrieve(URL % args.release, tarball)
    src = os.path.join(work, "src")
    os.mkdir(src)
    with tarfile.open(tarball) as tar:
        for member in SOURCES + ["version"]:
            tar.extract(member, src, filter="data")
    with open(os.path.join(src, "version")) as f:
        release = f.read().strip()
    if args.release is not None and args.release != release:
        sys.exit("the tarball is release %s, not %s" % (release, args.release))
    out = os.path.join(work, "zoneinfo")
    subprocess.run(["zic", "-b", "slim", "-d", out] + [os.path.join(src, s) for s in SOURCES],
                   check=True)
    return release, out


def render_table(release, zones):
    at, off = [], []
    lines = []
    w = lines.append
    w("-- time_zones.iron -- the time zones `Zone.named` knows (manual 9.6.3).")
    w("--")
    w("-- GENERATED by scripts/gen_tzdata.py from release %s of the IANA time" % release)
    w("-- zone database (https://www.iana.org/time-zones). Do not edit: run the")
    w("-- script with a newer release instead.")
    w("--")
    w("-- For each zone: the offset from UTC, in seconds east, before its first")
    w("-- change; every change the database lists (the instant, in seconds since")
    w("-- the Unix epoch, and the offset from then on); and the rule for the")
    w("-- years after the last one, when the zone still changes its clocks.")
    w("")
    w("val __TZ_RELEASE: String = \"%s\"" % release)
    w("val __TZ_ZONE_COUNT: Int = %d" % len(zones))
    w("")
    w("func __tz_zone_name(zone: Int) -> String {")
    for i, (name, *_rest) in enumerate(zones):
        w("    if zone == %d { return \"%s\" }" % (i + 1, name))
    w("    assert(false, \"Zone: not a zone of the time zone table\")")
    w("    return \"\"")
    w("}")
    w("")
    w("-- First and one past the last index of the zone's changes in __TZ_AT and")
    w("-- __TZ_OFFSET, and its offset before the first.")
    w("func __tz_zone_range(zone: Int) -> (Int, Int, Int) {")
    for i, (name, initial, transitions, _tz) in enumerate(zones):
        first = len(at)
        for t, o in transitions:
            at.append(t)
            off.append(o)
        w("    if zone == %d { return (%d, %d, %d) }" % (i + 1, first, len(at), initial))
    w("    assert(false, \"Zone: not a zone of the time zone table\")")
    w("    return (0, 0, 0)")
    w("}")
    w("")
    w("-- The rule after the zone's last listed change: whether it has one, the")
    w("-- standard and the daylight offset, then month, week (5 is the last),")
    w("-- weekday (0 is Sunday) and second of the local day at which daylight")
    w("-- time starts, and the same four for its end.")
    w("func __tz_zone_rule(zone: Int) -> (Bool, Int, Int, Int, Int, Int, Int, Int, Int, Int, Int) {")
    for i, (name, _initial, _transitions, tz) in enumerate(zones):
        std, rule = parse_posix_tz(tz)
        if rule is None:
            w("    if zone == %d { return (false, %d, %d, 0, 0, 0, 0, 0, 0, 0, 0) }  -- %s" % (i + 1, std, std, tz))
        else:
            dst, s, e = rule
            w("    if zone == %d { return (true, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d) }  -- %s"
              % ((i + 1, std, dst) + s + e + (tz,)))
    w("    assert(false, \"Zone: not a zone of the time zone table\")")
    w("    return (false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)")
    w("}")
    w("")
    for label, values in (("__TZ_AT", at), ("__TZ_OFFSET", off)):
        w("val %s: [Int; %d] = [" % (label, len(values)))
        for i in range(0, len(values), 8):
            w("    " + " ".join("%d," % v for v in values[i:i + 8]))
        w("]")
        w("")
    return "\n".join(lines)


def iso(dt):
    return dt.strftime("%Y-%m-%dT%H:%M:%S")


def render_expected(release, zones, zonedir):
    """What tests/integration/time_zones/zone_table.iron prints."""
    utc = datetime.timezone.utc
    epoch = datetime.datetime(1970, 1, 1, tzinfo=utc)
    lines = ["tzdata %s" % release]
    zoneinfo.reset_tzpath([zonedir])
    zoneinfo.ZoneInfo.clear_cache()
    for name, initial, transitions, _tz in zones:
        zone = zoneinfo.ZoneInfo(name)

        def offset(t):
            return int((epoch + datetime.timedelta(seconds=t)).astimezone(zone)
                       .utcoffset().total_seconds())

        # Changes: listed ones, then found by walking the rule's years a day
        # at a time and bisecting.
        lo = int((datetime.datetime(FIRST_YEAR, 1, 1, tzinfo=utc) - epoch).total_seconds())
        hi = int((datetime.datetime(LAST_YEAR + 1, 1, 1, tzinfo=utc) - epoch).total_seconds())
        changes = []
        t, prev = lo, offset(lo)
        while t < hi:
            nxt = t + 86400
            cur = offset(nxt)
            if cur != prev:
                a, b = t, nxt
                while b - a > 1:
                    mid = (a + b) // 2
                    if offset(mid) == prev:
                        a = mid
                    else:
                        b = mid
                changes.append((b, prev, cur))
                # A second change within the same day would be missed: none
                # of the embedded zones has one, and the count below would
                # differ from the table's if one appeared.
            t, prev = nxt, cur
        listed = [x for x in transitions if lo <= x[0] < hi]
        found = set(c[0] for c in changes)
        # A listed transition that changes only the abbreviation or the
        # daylight flag, not the offset, is not a change of the clock.
        missing = [x[0] for x in listed if x[0] not in found and offset(x[0] - 1) != offset(x[0])]
        if missing:
            sys.exit("%s: changes of the table not found by the walk: %r" % (name, missing))
        lines.append("zone %s changes %d" % (name, len(changes)))
        for at, before, after in changes:
            # The offset on each side, and the local times around the change:
            # one second before the earlier wall time, the two wall times of
            # the change itself, and the middle of the gap or the overlap.
            lines.append("%d %d %d" % (at, before, after))
            for local in sorted(set([at + min(before, after) - 1, at + before, at + after,
                                     at + (before + after) // 2, at + max(before, after)])):
                wall = epoch.replace(tzinfo=None) + datetime.timedelta(seconds=local)
                first = wall.replace(tzinfo=zone, fold=0)
                second = wall.replace(tzinfo=zone, fold=1)
                t0 = int((first - epoch).total_seconds())
                t1 = int((second - epoch).total_seconds())
                # zoneinfo: for a time that exists once both folds agree;
                # twice, fold 0 is the earlier; never, fold 0 uses the offset
                # before the change and so lands after fold 1.
                if t0 == t1:
                    lines.append("  %s once %d" % (iso(wall), t0))
                elif t0 < t1:
                    lines.append("  %s twice %d %d" % (iso(wall), t0, t1))
                else:
                    lines.append("  %s never %d" % (iso(wall), at))
        # Instants between the changes: every 97 days and 11 hours.
        total = 0
        step = 97 * 86400 + 11 * 3600
        t = lo + 12345
        while t < hi:
            total = (total * 31 + offset(t) + 100000) % 1000000007
            t += step
        lines.append("samples %d" % total)
    return "\n".join(lines) + "\n"


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--release", help="the IANA release, for example 2026f")
    p.add_argument("--tarball", help="a tzdata tarball already downloaded")
    p.add_argument("--check", action="store_true",
                   help="exit 1 if the files in the repository differ; write nothing")
    args = p.parse_args()
    with tempfile.TemporaryDirectory() as work:
        release, zonedir = compile_release(args, work)
        zones = []
        for name in ZONES:
            initial, transitions, tz = read_tzif(os.path.join(zonedir, name))
            zones.append((name, initial, transitions, tz))
        table = render_table(release, zones)
        expected = render_expected(release, zones, zonedir)
    status = 0
    for path, text in ((TABLE, table), (EXPECTED, expected)):
        if args.check:
            try:
                with open(path) as f:
                    same = f.read() == text
            except FileNotFoundError:
                same = False
            if not same:
                print("differs from release %s: %s" % (release, os.path.relpath(path, ROOT)))
                status = 1
        else:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(text)
            print("wrote %s" % os.path.relpath(path, ROOT))
    return status


if __name__ == "__main__":
    sys.exit(main())
