#!/usr/bin/env python3
"""compress_ops.py: the compress module against the reference tools (#2694).

One Iron program (compress_tool.iron) is built once and run for every
case; it does one operation per run and prints its outcome.

  1. Fixtures written by the reference tools (fixtures/, see its README):
     each is decompressed whole, through a reader in pieces, and by lines,
     and gives the bytes the tool was given. Several frames, gzip members,
     skippable frames, an empty file.
  2. Both directions on generated data (empty, one byte, text, bytes that
     do not compress, 5 MiB that do, a line longer than any buffer), at
     the lowest, the default and the highest level: whole buffers and
     writers, read back whole and through readers with pieces of 1 byte to
     3 MiB. Python's gzip and zlib modules check every gzip and zlib
     result, and write the zlib streams of others; the zstd, gzip
     and lz4 tools check and produce archives when they are installed
     (ZSTD, GZIP_TOOL, LZ4 name them; PATH otherwise).
  3. A reader on a pipe that delivers a few bytes at a time (POSIX).
  4. Failures are values: an archive cut at every length is Truncated, a
     changed checksum is BadChecksum, another format is NotThisFormat,
     bytes after a frame are Corrupt, a zstd dictionary or a window over
     the limit is Unsupported, a missing file is Io(NotFound), a full
     device is Io(DiskFull) (Linux), an archive whose writer never
     finished is Truncated for the tools too.
  5. Every input changed at random (fixed seeds): no run crashes, the
     whole-buffer and the reader results agree, and what Python's zlib
     accepts or refuses is what Gzip and Zlib accept or refuse.
  6. Use after close and after finish is Io(Closed) with the path; a
     level outside the range and a negative max_bytes stop the program
     with a message.
  7. Two tasks read lines through one reader: every line once.
  8. An archive inside a file, through writer(file) and reader(file).
  9. Gzip on whole buffers, which has a decoder and an encoder of its own
     in front of zlib (#3279): data at the edges of the format (runs, short
     periods, matches at the largest distance and one past it, noise,
     changes between kinds) at every level, read back by zlib and by
     Gzip, and streams from zlib with every strategy, window and block
     kind, with several members, header fields, a wrong length, cut and
     changed.
 10. Lz4 and Zlib on the program's own buffers (lz4_buffers.iron and
     zlib_buffers.iron), also in a debug build, which stops at an integer
     overflow.
 11. A build for the web target names the module and stops.

With --sanitize the program is built with AddressSanitizer and
UndefinedBehaviorSanitizer (IRON_CFLAGS), and with --valgrind the smaller
cases run under valgrind when it is installed.

With --windows the program is built for windows-x86_64 and run under
Wine, with the runtime bundle tests/windows/winrt.py finds or builds
(--runtime-cache=DIR); exit status 77 when that cannot be done here.
This mode is run by hand and is not a test of the suite: it starts Wine
once per case, about a thousand times with --quick, and where the init
process does not reap orphans (a container whose first process is not an
init) each start leaves an entry in the process table for good.

Usage: compress_ops.py IRONC_BIN [--sanitize] [--valgrind] [--quick]
                       [--windows [--runtime-cache=DIR]]
"""
import gzip
import hashlib
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = os.path.join(HERE, "fixtures")
FORMATS = ("zstd", "gzip", "lz4", "zlib")
EXT = {"zstd": "zst", "gzip": "gz", "lz4": "lz4", "zlib": "zz"}
LEVELS = {"zstd": (1, 3, 22), "gzip": (1, 6, 9), "lz4": (1, 3, 12), "zlib": (1, 6, 9)}
MOD = 1000000007

failures = []
checks = 0
scratch_dir = None


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        failures.append(what)
        print("FAIL: " + what)


def tool_hash(data):
    h = 7
    for b in data:
        h = (h * 31 + b) % MOD
    return h


class Tool:
    def __init__(self, binary, wrapper, extra_env, launcher=()):
        self.binary = binary
        self.launcher = list(launcher)
        self.wrapper = wrapper
        self.extra_env = extra_env

    def run(self, fmt, op, source="", target="", chunk=65536, level=None, plain=False):
        env = dict(os.environ)
        env.update(self.extra_env)
        env.update(CZ_FORMAT=fmt, CZ_OP=op, CZ_IN=source, CZ_OUT=target, CZ_CHUNK=str(chunk),
                   CZ_LEVEL=str(LEVELS[fmt][1] if level is None else level))
        cmd = ([] if plain else list(self.wrapper)) + self.launcher + [self.binary]
        done = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=1200)
        return done.returncode, done.stdout.decode("utf-8", "replace").replace("\r\n", "\n").strip(), \
            done.stderr.decode("utf-8", "replace").replace("\r\n", "\n")

    def out(self, *args, **kwargs):
        code, out, err = self.run(*args, **kwargs)
        if code != 0:
            return "exit %d: %s %s" % (code, out, err.strip()[-400:])
        return out


def read(path):
    with open(path, "rb") as f:
        return f.read()


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)


def find_tool(env_name, name):
    path = os.environ.get(env_name) or shutil.which(name)
    return path if path and os.path.exists(path) else None


def gnu_gzip(path):
    """Is the tool GNU gzip? Apple's does not read a member with zero bytes
    after it as GNU gzip does (#3059)."""
    done = subprocess.run([path, "--version"], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=60)
    first = done.stdout.decode("utf-8", "replace").splitlines()[:1]
    return done.returncode == 0 and bool(first) and first[0].startswith("gzip ")


def reference_decode(tools, fmt, path):
    """The bytes the reference tool reads from the archive, or None when it
    refuses it; False when there is no tool for the format."""
    if fmt == "zlib":
        try:
            return zlib_strict(read(path))
        except Exception:
            return None
    if fmt == "gzip" and not tools.get("gzip"):
        try:
            return gzip.decompress(read(path))
        except Exception:
            return None
    binary = tools.get(fmt)
    if not binary:
        return False
    done = subprocess.run([binary, "-d", "-c", path], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=600)
    return done.stdout if done.returncode == 0 else None


def reference_encode(tools, fmt, source, target, args=()):
    if fmt == "zlib":
        write(target, deflated(read(source), *args, wrapper=0))
        return True
    binary = tools.get(fmt)
    if not binary:
        if fmt != "gzip":
            return False
        write(target, gzip.compress(read(source), 6, mtime=0))
        return True
    with open(target, "wb") as out:
        subprocess.run([binary, "-c", *args, source], stdout=out, stderr=subprocess.PIPE,
                       check=True, timeout=600)
    return True


def datasets(work, quick):
    rng = random.Random(2694)
    text = "".join("%d,ESM0,%.2f,%d\n" % (1275868800 + i, 1050 + (i % 97) * 0.25, rng.randrange(1000))
                   for i in range(2000)).encode()
    sets = {
        "empty": b"",
        "one": b"x",
        "text": text,
        "noise": bytes(rng.getrandbits(8) for _ in range(300000)),
        "longline": b"a," * 150000 + b"\nshort\n" + b"b" * 70000,
    }
    if not quick:
        row = bytearray()
        i = 0
        while len(row) < 5 * 1024 * 1024:
            row += b"%d,%d,%d\n" % (i, i * i % 1009, rng.randrange(50))
            i += 1
        sets["large"] = bytes(row)
    paths = {}
    for name, data in sets.items():
        paths[name] = os.path.join(work, "data-" + name)
        write(paths[name], data)
    return sets, paths


def as_lines(data):
    """What read_line gives, each followed by "\\n"."""
    if not data:
        return b""
    parts = data.split(b"\n")
    if parts[-1] == b"":
        parts.pop()
    return b"".join((p[:-1] if p.endswith(b"\r") else p) + b"\n" for p in parts)


def fixtures(tool, work):
    plain = {"text": read(os.path.join(FIXTURES, "text.txt")), "empty": b""}
    cases = [
        ("zstd", "text.txt.zst", plain["text"]), ("zstd", "text-19.zst", plain["text"]),
        ("zstd", "text-nocheck.zst", plain["text"]), ("zstd", "empty.txt.zst", b""),
        ("zstd", "two-frames.zst", plain["text"] * 2), ("zstd", "skippable.zst", plain["text"]),
        ("gzip", "text.txt.gz", plain["text"]), ("gzip", "text-n9.gz", plain["text"]),
        ("gzip", "empty.txt.gz", b""), ("gzip", "two-members.gz", plain["text"] * 2),
        ("lz4", "text.txt.lz4", plain["text"]), ("lz4", "text-hc.lz4", plain["text"]),
        ("lz4", "text-bd.lz4", plain["text"]), ("lz4", "empty.txt.lz4", b""),
        ("lz4", "two-frames.lz4", plain["text"] * 2), ("lz4", "skippable.lz4", plain["text"]),
        ("zlib", "text.txt.zz", plain["text"]), ("zlib", "empty.txt.zz", b""),
    ]
    out = os.path.join(work, "fixture.out")
    for fmt, name, expect in cases:
        path = os.path.join(FIXTURES, name)
        for op, chunk, want in (("unpack", 0, expect), ("stream", 1000, expect), ("stream", 1, expect),
                                ("lines", 0, as_lines(expect))):
            if os.path.exists(out):
                os.remove(out)
            got = tool.out(fmt, op, path, out, chunk=chunk or 65536)
            ok = got.startswith("ok ") and os.path.exists(out) and read(out) == want
            check(ok, "fixture %s %s chunk %d: %s" % (name, op, chunk, got))
    # A line, then the rest in pieces: read and read_line take from one stream.
    got = tool.out("gzip", "mixed", os.path.join(FIXTURES, "text.txt.gz"), out, chunk=5)
    first, _, rest = plain["text"].partition(b"\n")
    check(got == "ok 1" and read(out) == first + b"\n" + rest, "mixed read_line and read: " + got)
    # What the tools write and this library does not read.
    got = tool.out("lz4", "unpack", os.path.join(FIXTURES, "legacy.lz4"), out)
    check(got == "err NotThisFormat", "lz4 legacy format: " + got)
    for op in ("unpack", "count"):
        got = tool.out("zstd", op, os.path.join(FIXTURES, "text-dict.zst"), out)
        check(got == "err Unsupported(a zstd frame that needs a dictionary)", "zstd dictionary %s: %s" % (op, got))
        got = tool.out("zlib", op, os.path.join(FIXTURES, "text-dict.zz"), out)
        check(got == "err Unsupported(a zlib stream that needs a dictionary)", "zlib dictionary %s: %s" % (op, got))


def round_trips(tool, tools, work, sets, paths, quick):
    for fmt in FORMATS:
        for name, data in sets.items():
            levels = LEVELS[fmt] if name in ("text", "empty") or (name == "large" and fmt != "zstd") \
                else LEVELS[fmt][:2]
            if quick:
                levels = LEVELS[fmt][1:2]
            for level in levels:
                tag = "%s %s level %d" % (fmt, name, level)
                packed = os.path.join(work, "packed")
                written = os.path.join(work, "written")
                back = os.path.join(work, "back")
                got = tool.out(fmt, "pack", paths[name], packed, level=level)
                check(got == "ok %d" % os.path.getsize(packed), tag + " pack: " + got)
                got = tool.out(fmt, "unpack", packed, back)
                check(got == "ok %d" % len(data) and read(back) == data, tag + " unpack of pack: " + got)
                ref = reference_decode(tools, fmt, packed)
                if ref is not False:
                    check(ref == data, tag + ": the reference tool reads the packed bytes")
                # Twice the same bytes: nothing of the run is in them.
                again = os.path.join(work, "packed2")
                tool.out(fmt, "pack", paths[name], again, level=level)
                check(read(again) == read(packed), tag + ": the same input gives the same bytes")
                got = tool.out(fmt, "write", paths[name], written, chunk=30011, level=level)
                check(got == "ok %d" % len(data), tag + " write: " + got)
                ref = reference_decode(tools, fmt, written)
                if ref is not False:
                    check(ref == data, tag + ": the reference tool reads the written file")
                chunks = (1 << 20,) if quick or len(data) > 1000000 else (1, 7, 65536, 3 << 20)
                if name == "large":
                    chunks = (4097, 3 << 20)
                for chunk in chunks:
                    if chunk == 1 and len(data) > 100000:
                        continue
                    got = tool.out(fmt, "stream", written, back, chunk=chunk)
                    check(got == "ok %d" % len(data) and read(back) == data,
                          "%s stream chunk %d: %s" % (tag, chunk, got))
                if level == levels[0]:
                    got = tool.out(fmt, "lines", written, back)
                    check(got.startswith("ok ") and read(back) == as_lines(data), tag + " lines: " + got)
                    got = tool.out(fmt, "unfinished", paths[name], written, chunk=30011, level=level)
                    check(got == "ok %d" % len(data), tag + " unfinished write: " + got)
                    got = tool.out(fmt, "count", written)
                    check(got.startswith("err Truncated"), tag + " unfinished archive read: " + got)
                    ref = reference_decode(tools, fmt, written)
                    # (An lz4 writer with nothing to write has written
                    # nothing yet, and the lz4 tool takes an empty file.)
                    if ref is not False and not (fmt == "lz4" and os.path.getsize(written) == 0):
                        check(ref is None, tag + ": the reference tool refuses the unfinished archive")
        # Archives of the reference tool, with options that change the frames.
        options = {
            "zstd": ([], ["-19"], ["--long=27"], ["--no-check"], ["-B4096"] if False else ["--fast=3"]),
            "gzip": ([], ["-9"], ["-1", "-n"]),
            "lz4": ([], ["-9"], ["-BD", "-B4"], ["--no-frame-crc"], ["-BX"]),
            # level, bits of the window, memory, strategy
            "zlib": ([], [9], [1], [0], [6, 9, 1], [6, 15, 8, zlib.Z_FIXED]),
        }[fmt]
        for name in ("text", "noise", "large", "longline"):
            if name not in sets:
                continue
            for args in options if not quick else options[:1]:
                archive = os.path.join(work, "ref." + EXT[fmt])
                if reference_encode(tools, fmt, paths[name], archive, args) is False:
                    continue
                back = os.path.join(work, "back")
                tag = "%s of the tool (%s) %s" % (fmt, " ".join(map(str, args)), name)
                got = tool.out(fmt, "unpack", archive, back)
                check(got == "ok %d" % len(sets[name]) and read(back) == sets[name], tag + " unpack: " + got)
                got = tool.out(fmt, "stream", archive, back, chunk=100000)
                check(got == "ok %d" % len(sets[name]) and read(back) == sets[name], tag + " stream: " + got)
                # Three archives in a row are one stream, except for zlib,
                # where a stream is all there is.
                triple = os.path.join(work, "triple")
                write(triple, read(archive) * 3)
                got = tool.out(fmt, "count", triple, chunk=1 << 20)
                want = "err Corrupt after %d" % len(sets[name]) if fmt == "zlib" else "ok %d" % (3 * len(sets[name]))
                check(got == want, tag + " three frames: " + got)


def pipe_reader(tool, work, sets, paths):
    if not hasattr(os, "mkfifo"):
        return
    for fmt in FORMATS:
        packed = os.path.join(work, "pipe.packed")
        tool.out(fmt, "pack", paths["text"], packed)
        copies = 1 if fmt == "zlib" else 2
        data = read(packed) * copies
        fifo = os.path.join(work, "fifo")
        if os.path.exists(fifo):
            os.remove(fifo)
        os.mkfifo(fifo)

        def feed():
            rng = random.Random(7)
            with open(fifo, "wb", buffering=0) as f:
                at = 0
                while at < len(data):
                    step = rng.choice((1, 1, 2, 3, 5, 700))
                    f.write(data[at:at + step])
                    at += step

        feeder = threading.Thread(target=feed)
        feeder.start()
        back = os.path.join(work, "pipe.back")
        got = tool.out(fmt, "lines", fifo, back)
        feeder.join()
        check(got.startswith("ok ") and read(back) == as_lines(sets["text"] * copies),
              "%s lines from a pipe: %s" % (fmt, got))


def bundle(path, inputs):
    with open(path, "wb") as f:
        for data in inputs:
            f.write(b"%d\n" % len(data))
            f.write(data)


def sweep(tool, fmt, work, inputs, chunk=4096):
    """Runs every input through the tool: [(whole, stream)] result texts."""
    path = os.path.join(work, "bundle")
    bundle(path, inputs)
    code, out, err = tool.run(fmt, "sweep", path, os.path.join(scratch_dir, "scratch"), chunk=chunk)
    results = []
    if code != 0:
        check(False, "%s sweep stopped with exit %d: %s" % (fmt, code, err.strip()[-600:]))
        return None
    for line in out.splitlines():
        index, _, rest = line.partition(" whole ")
        # (the text of an error may hold the word too)
        whole, stream = re.match(r"(.*?) stream ((?:ok|err) .*)", rest).groups()
        results.append((whole, stream))
    check(len(results) == len(inputs), "%s sweep: %d results for %d inputs" % (fmt, len(results), len(inputs)))
    return results if len(results) == len(inputs) else None


def expect_ok(data):
    return "ok %d %d" % (len(data), tool_hash(data))


def failures_are_values(tool, tools, work, sets, paths):
    text = read(os.path.join(FIXTURES, "text.txt"))
    archives = {"zstd": read(os.path.join(FIXTURES, "text.txt.zst")),
                "gzip": read(os.path.join(FIXTURES, "text.txt.gz")),
                "lz4": read(os.path.join(FIXTURES, "text.txt.lz4")),
                "zlib": read(os.path.join(FIXTURES, "text.txt.zz"))}
    for fmt in FORMATS:
        whole = archives[fmt]
        # Cut at every length: never the data, never a crash.
        cuts = [whole[:n] for n in range(len(whole))]
        results = sweep(tool, fmt, work, cuts, chunk=64)
        if results:
            for n, (a, b) in enumerate(results):
                check(a == "err Truncated", "%s cut at %d of %d, whole: %s" % (fmt, n, len(whole), a))
                check(b.startswith("err Truncated"), "%s cut at %d of %d, stream: %s" % (fmt, n, len(whole), b))
        # Two frames cut inside the second: the first frame's bytes come, then the error.
        # (zlib has no second: below, with the bytes after a frame.)
        results = fmt != "zlib" and sweep(tool, fmt, work, [whole + whole[:len(whole) // 2]], chunk=64)
        if results:
            check(results[0][0] == "err Truncated", "%s second frame cut, whole: %s" % (fmt, results[0][0]))
            check(results[0][1].startswith("err Truncated after "),
                  "%s second frame cut, stream: %s" % (fmt, results[0][1]))
        # The other formats, text, zero bytes, and bytes after a frame.
        others = [archives[o] for o in FORMATS if o != fmt] + [text, b"\0" * 64, b"PK\x03\x04" + b"\0" * 30]
        results = sweep(tool, fmt, work, others)
        if results:
            for n, (a, b) in enumerate(results):
                check(a == "err NotThisFormat" and b == "err NotThisFormat",
                      "%s given input %d of another kind: %s / %s" % (fmt, n, a, b))
        zeros = [b"\0\0\0\0", b"\0" * 300000]
        after = [b"garbage!", archives["gzip" if fmt != "gzip" else "lz4"], b"\0" * 8 + b"x",
                 b"\0" * 300000 + b"x", b"\0" * 512 + whole]
        if fmt != "gzip":
            after += zeros
        if fmt == "zlib":
            after += [whole, whole[:len(whole) // 2], b"\0", b"\x78"]
        results = sweep(tool, fmt, work, [whole + tail for tail in after])
        if results:
            for n, (a, b) in enumerate(results):
                check(a == "err Corrupt", "%s with bytes after the frame (%d), whole: %s" % (fmt, n, a))
                check(b == "err Corrupt after %d" % len(text),
                      "%s with bytes after the frame (%d), stream: %s" % (fmt, n, b))
        if fmt == "gzip":
            # Zero bytes from the last member to the end are padding, as
            # for the gzip tool: one byte, a block, more than one buffer.
            padded = [whole + tail for tail in zeros + [b"\0", b"\0" * 512]] + [whole + whole + b"\0" * 7]
            results = sweep(tool, fmt, work, [whole, whole + whole] + padded)
            if results:
                for n, (a, b) in enumerate(results[2:]):
                    want = results[1] if n == len(padded) - 1 else results[0]
                    check(a.startswith("ok ") and (a, b) == want,
                          "gzip with zero padding (%d): %s / %s" % (n, a, b))
            if tools["gzip"] and not gnu_gzip(tools["gzip"]):
                print("the gzip tool is not GNU gzip: not asked how it reads zero padding", flush=True)
            elif tools["gzip"]:
                path = os.path.join(work, "padded.gz")
                write(path, whole + b"\0" * 512)
                check(reference_decode(tools, "gzip", path) == text, "the gzip tool reads past zero padding")
        # A failure that cuts a line: read_line reports it and gives no
        # part of the line, and no later call gives data. The stored gzip
        # member has every byte of the cut line decoded before the end.
        cut = whole[:-4]
        if fmt == "gzip":
            body = zlib.compressobj(0, zlib.DEFLATED, 16 + zlib.MAX_WBITS)
            cut = (body.compress(b"l1\r\nl2\npartial") + body.flush())[:-4]
        path = os.path.join(work, "cut." + EXT[fmt])
        write(path, cut)
        got = tool.out(fmt, "afterfail", path)
        rows = got.splitlines()
        check(len(rows) == 3 and rows[0].startswith("lines ") and rows[0].endswith(" then Truncated")
              and rows[1:] == ["line Truncated", "read Truncated"]
              and (fmt != "gzip" or rows[0] == "lines 2 then Truncated"),
              "%s after a failure reported by read_line: %s" % (fmt, got))
        # Every single-byte change: never the original data as a success
        # unless the byte carries no data, and the two ways agree.
        changed = []
        for at in range(len(whole)):
            for flip in (0x01, 0x80):
                changed.append(whole[:at] + bytes([whole[at] ^ flip]) + whole[at + 1:])
        results = sweep(tool, fmt, work, changed)
        if results:
            good = 0
            for n, (a, b) in enumerate(results):
                agree = (a.startswith("ok ") and a == b) or \
                        (a.startswith("err ") and b.startswith(a) and (b == a or b.startswith(a + " after ")))
                check(agree, "%s byte %d changed: whole %s, stream %s" % (fmt, n // 2, a, b))
                if a.startswith("ok ") and a != expect_ok(text):
                    # Decoded to other data without an error: only where
                    # the format has no check over the changed byte.
                    good += 1
                if fmt in STRICT:
                    try:
                        ref = expect_ok(STRICT[fmt](changed[n]))
                    except Exception:
                        ref = "err"
                    check(a.startswith(ref), "%s byte %d changed: zlib says %s, Iron says %s" % (fmt, n // 2, ref, a))
            check(good == 0, "%s: %d changed archives decoded to other data without an error" % (fmt, good))

    # The checksums, by position in each format.
    gz = archives["gzip"]
    crc_changed = gz[:-8] + bytes([gz[-8] ^ 1]) + gz[-7:]
    size_changed = gz[:-1] + bytes([gz[-1] ^ 1])
    zs = archives["zstd"]
    zs_changed = zs[:-1] + bytes([zs[-1] ^ 1])
    lz = archives["lz4"]
    lz_changed = lz[:-1] + bytes([lz[-1] ^ 1])
    zz = archives["zlib"]
    zz_changed = zz[:-1] + bytes([zz[-1] ^ 1])
    for fmt, data, what in (("gzip", crc_changed, "CRC"), ("gzip", size_changed, "length"),
                            ("zstd", zs_changed, "checksum"), ("lz4", lz_changed, "checksum"),
                            ("zlib", zz_changed, "checksum")):
        results = sweep(tool, fmt, work, [data])
        if results:
            check(results[0][0] == "err BadChecksum", "%s with a changed %s, whole: %s" % (fmt, what, results[0][0]))
            check(results[0][1].startswith("err BadChecksum"),
                  "%s with a changed %s, stream: %s" % (fmt, what, results[0][1]))
    # A zstd frame that asks for a 2 GiB window: refused before any memory is taken.
    window = b"\x28\xb5\x2f\xfd" + b"\x00" + b"\xa8" + b"\x01\x00\x00"
    results = sweep(tool, "zstd", work, [window])
    if results:
        check(results[0][0] == "err Unsupported(a zstd window larger than 128 MiB)",
              "zstd window over the limit: " + results[0][0])
    # Files.
    out = os.path.join(work, "out")
    for fmt in FORMATS:
        for op in ("stream", "lines"):
            got = tool.out(fmt, op, os.path.join(work, "no-such-file"), out)
            check(got == "err Io(NotFound)", "%s %s of a missing file: %s" % (fmt, op, got))
        got = tool.out(fmt, "count", work)
        check(got == "err Io(IsDirectory)", "%s reader of a directory: %s" % (fmt, got))
        got = tool.out(fmt, "write", paths["text"], os.path.join(work, "no-such-dir", "x"))
        check(got == "err Io(NotFound)", "%s writer in a missing directory: %s" % (fmt, got))
        if sys.platform.startswith("linux") and os.path.exists("/dev/full"):
            got = tool.out(fmt, "write", paths["noise"], "/dev/full", chunk=4096)
            check(got.startswith("err Io(DiskFull)"), "%s writer on a full device: %s" % (fmt, got))


def checksum_kernels(tool, work):
    """The CRC-32 of gzip has a path for processors with carry-less
    multiplication (#3278). Python's archives carry the right sum: every
    length around the 16 and 64 byte steps, and one across several reads,
    must pass, and fail once the sum is changed, on that path and on the
    tables (IRON_CPU=baseline)."""
    rng = random.Random(3278)
    for chunk, lengths in ((13, list(range(0, 330))), (4096, [4095, 4096, 4097, 70001, 1 << 20])):
        data = [rng.randbytes(n) for n in lengths]
        good = [gzip.compress(d, 1, mtime=0) for d in data]
        bad = [g[:-8] + bytes([g[-8] ^ 1]) + g[-7:] for g in good]
        for cpu in ({}, {"IRON_CPU": "baseline"}):
            there = Tool(tool.binary, tool.wrapper, dict(tool.extra_env, **cpu), tool.launcher)
            for n, (a, b) in enumerate(sweep(there, "gzip", work, good + bad, chunk=chunk) or []):
                want = expect_ok(data[n]) if n < len(data) else "err BadChecksum"
                check(a == want and b.startswith(want),
                      "gzip checksum of %d bytes %s: %s / %s" % (lengths[n % len(data)], cpu, a, b))


def random_changes(tool, work, sets, paths, rounds):
    """Random edits of valid archives: the program survives all of them and
    its two ways of decoding agree; Python's zlib agrees on gzip and zlib."""
    for fmt in FORMATS:
        seeds = []
        # Small data: the tool hashes every result in Iron code.
        small = os.path.join(work, "small")
        write(small, sets["text"][:6000] + bytes(range(256)) * 4)
        for source in (small, paths["one"], paths["empty"]):
            for level in LEVELS[fmt][:2]:
                packed = os.path.join(work, "seed")
                tool.out(fmt, "pack", source, packed, level=level)
                seeds.append(read(packed))
        for name in os.listdir(FIXTURES):
            if name.endswith("." + EXT[fmt]):
                seeds.append(read(os.path.join(FIXTURES, name)))
        rng = random.Random(26940 + FORMATS.index(fmt))
        inputs = []
        for _ in range(rounds):
            data = bytearray(rng.choice(seeds)[:20000])
            for _ in range(rng.randrange(1, 4)):
                kind = rng.randrange(6)
                at = rng.randrange(len(data) + 1)
                if kind == 0 and data:
                    data[at % len(data)] = rng.randrange(256)
                elif kind == 1 and data:
                    data[at % len(data)] ^= 1 << rng.randrange(8)
                elif kind == 2:
                    del data[at:at + rng.randrange(1, 9)]
                elif kind == 3:
                    data[at:at] = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 9)))
                elif kind == 4:
                    data = data[:at]
                else:
                    other = rng.choice(seeds)
                    cut = rng.randrange(len(other) + 1)
                    data[at:at] = other[cut:cut + rng.randrange(1, 200)]
            inputs.append(bytes(data))
        results = sweep(tool, fmt, work, inputs, chunk=rng.choice((13, 4096, 100000)))
        if not results:
            continue
        for n, (a, b) in enumerate(results):
            agree = (a.startswith("ok ") and a == b) or \
                    (a.startswith("err ") and (b == a or b.startswith(a + " after ")))
            check(agree, "%s random change %d: whole %s, stream %s" % (fmt, n, a, b))
            if fmt in STRICT:
                try:
                    ref = expect_ok(STRICT[fmt](inputs[n]))
                except Exception:
                    ref = "err"
                check(a.startswith(ref), "%s random change %d: zlib says %s, Iron says %s" % (fmt, n, ref, a))


def gzip_strict(data):
    """Every gzip member of `data` with zlib, as Gzip reads them: after
    the last member, nothing or zero bytes to the end."""
    out = b""
    if not data:
        raise ValueError("empty")
    first = True
    while data:
        if not first and not data.strip(b"\0"):
            break
        first = False
        d = zlib.decompressobj(16 + zlib.MAX_WBITS)
        out += d.decompress(data)
        if not d.eof:
            raise ValueError("truncated")
        data = d.unused_data
    return out


def zlib_strict(data):
    """The one zlib stream that `data` is, with nothing after it."""
    d = zlib.decompressobj()
    out = d.decompress(data)
    if not d.eof or d.unused_data:
        raise ValueError("truncated, or bytes after the stream")
    return out


STRICT = {"gzip": gzip_strict, "zlib": zlib_strict}


def edge_data():
    """Data at the edges of deflate."""
    rng = random.Random(3279)
    noise = rng.randbytes(200000)
    words = [rng.randbytes(rng.randrange(2, 12)) for _ in range(500)]
    text = b"".join(rng.choice(words) for _ in range(40000))
    block = noise[:300]
    far = {}
    for distance in (32767, 32768, 32769):
        gap = noise[1000:1000 + distance - len(block)]
        far["distance %d" % distance] = block + gap + block + gap[:5000] + block
    return dict({
        "zeros": bytes(1000003),
        "two symbols": bytes(rng.choice(b"ab") for _ in range(70000)),
        "one rare byte": b"a" * 40000 + b"b" + b"a" * 40000,
        "noise": noise,
        "every byte once": bytes(range(256)),
        "periods": b"".join((noise[p * 50:p * 50 + p] * 600)[:600 + p] for p in range(1, 80)),
        "long period": noise[:32768] * 4,
        "matches of 258": b"".join(block[:258] + bytes([i]) for i in range(256)),
        "text": text,
        "kinds in turn": b"".join(text[i:i + 30000] + noise[i:i + 30000] + bytes(20000)
                                  for i in range(0, 150000, 30000)),
        "steep code": b"".join(bytes([i]) * (1 << i) for i in range(18)),
    }, **far, **{"%d bytes" % n: text[:n] for n in (1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 63, 64, 65, 257,
                                                 258, 259, 4095, 4096, 4097, 4103, 4104, 4105, 8192,
                                                 8199, 32767, 32768, 32769, 65535, 65536, 65537)})


def deflated(data, level=6, wbits=15, memory=8, strategy=zlib.Z_DEFAULT_STRATEGY, flush=None, wrapper=16):
    """A gzip member from zlib, or with wrapper 0 a zlib stream; with
    `flush`, flushed that way every 5000 bytes."""
    c = zlib.compressobj(level, zlib.DEFLATED, wrapper + wbits, memory, strategy)
    if flush is None:
        return c.compress(data) + c.flush()
    out = b""
    for at in range(0, len(data), 5000):
        out += c.compress(data[at:at + 5000]) + c.flush(flush)
    return out + c.flush()


def whole_buffers(tool, work, quick):
    data = edge_data()
    source, packed = os.path.join(work, "edge"), os.path.join(work, "edge.gz")
    for name, plain in data.items():
        write(source, plain)
        for level in ((1, 6, 9) if quick else range(1, 10)):
            tag = "gzip of %s at level %d" % (name, level)
            if os.path.exists(packed):
                os.remove(packed)
            got = tool.out("gzip", "pack", source, packed, level=level)
            if not os.path.exists(packed):
                check(False, tag + ": " + got)
                continue
            result = read(packed)
            try:
                ok = got == "ok %d" % len(result) and gzip_strict(result) == plain
            except Exception as problem:
                ok, got = False, "%s, zlib: %s" % (got, problem)
            check(ok, tag + ": " + got)
            check(len(result) <= len(plain) + len(plain) // 1000 + 40,
                  "%s: %d bytes from %d" % (tag, len(result), len(plain)))
            check(result[:10] == deflated(b"", level)[:9] + b"\xff",
                  "%s: header %s" % (tag, result[:10].hex()))
            check(tool.out("gzip", "unpack", packed, source + ".back") == "ok %d" % len(plain)
                  and read(source + ".back") == plain, tag + ": read back")
    inputs, wants = [], []

    def expect(archive, want):
        inputs.append(archive)
        wants.append(want)

    # The tool hashes each result in Iron code: a part of the large ones.
    parts = {name: plain[:120000] for name, plain in data.items()}
    for plain in parts.values():
        want = expect_ok(plain)
        for level in (0, 1, 6, 9):
            expect(deflated(plain, level), want)
        for strategy in (zlib.Z_FILTERED, zlib.Z_HUFFMAN_ONLY, zlib.Z_RLE, zlib.Z_FIXED):
            expect(deflated(plain, strategy=strategy), want)
        expect(deflated(plain, wbits=9, memory=1), want)
        expect(deflated(plain, flush=zlib.Z_SYNC_FLUSH), want)
        expect(deflated(plain, flush=zlib.Z_FULL_FLUSH), want)
    text = parts["text"]
    member, second = deflated(text), deflated(parts["periods"])
    body, tail = member[10:-8], member[-8:]
    head = member[:3]
    both = expect_ok(text + parts["periods"])
    expect(member + second, both)
    expect(member + deflated(b"") + second + bytes(1000), both)
    expect(member + bytes(3), expect_ok(text))
    expect(member + b"\0\0x", None)
    expect(member + second[:-1], None)
    named = head + b"\x1e" + bytes(6) + b"\x04\0abcd" + b"name\0" + b"comment\0"
    expect(named + struct.pack("<H", zlib.crc32(named) & 0xffff) + body + tail, expect_ok(text))
    expect(named + struct.pack("<H", ~zlib.crc32(named) & 0xffff) + body + tail, None)
    expect(head + b"\x20" + member[4:], None)
    for size in (0, len(text) - 1, len(text) + 1, 0xffffffff):
        expect(member[:-4] + struct.pack("<I", size), None)
    small = deflated(text[:3000])
    for cut in range(len(small)):
        expect(small[:cut], None)
    # A distance past the start of the data, and codes no block may use.
    for bits in ("110" "0000001" "00000" "0000000", "110" "0000001" "11110" "0000000",
                 "110" "11000110" "00000" "0000000", "111", "100" + "0" * 40):
        raw = int(bits[::-1], 2).to_bytes(len(bits) // 8 + 1, "little")
        expect(member[:10] + raw + bytes(8), None)
        # The same behind output, where the fast loop is running.
        c = zlib.compressobj(6, zlib.DEFLATED, -15)
        start = c.compress(text) + c.flush(zlib.Z_FULL_FLUSH)
        expect(member[:10] + start + raw + bytes(600), None)
    for chunk in (4096, 100000):
        for n, (a, b) in enumerate(sweep(tool, "gzip", work, inputs, chunk=chunk) or []):
            want = wants[n]
            if want is None:
                ok = a.startswith("err ") and (b == a or b.startswith(a + " after "))
                try:
                    gzip_strict(inputs[n])
                    ok = False
                except Exception:
                    pass
            else:
                ok = a == want and b == want
            check(ok, "gzip stream %d of %d bytes: whole %s, stream %s, expected %s"
                  % (n, len(inputs[n]), a, b, want))


def closed_and_panics(tool, work, paths):
    for fmt in FORMATS:
        packed = os.path.join(work, "c." + EXT[fmt])
        tool.out(fmt, "pack", paths["text"], packed)
        target = os.path.join(work, "t." + EXT[fmt])
        got = tool.out(fmt, "closed", packed, target)
        base, tbase = os.path.basename(packed), os.path.basename(target)
        want = "\n".join([
            "read ok 4",
            "read after close Io(Closed(%s))" % base,
            "line after close Io(Closed(%s))" % base,
            "write ok", "finish ok",
            "write after finish Io(Closed(%s))" % tbase,
            "finish after finish Io(Closed(%s))" % tbase,
            "write after close Io(Closed(%s.2))" % tbase,
            "finish after close Io(Closed(%s.2))" % tbase,
        ])
        check(got == want, "%s after close and finish:\n%s" % (fmt, got))
        high = LEVELS[fmt][2]
        for level in (0, high + 1, -1):
            for op, name in (("pack", "compress"), ("write", "writer")):
                code, out, err = tool.run(fmt, op, paths["text"], target, level=level, plain=True)
                kind = {"zstd": "Zstd", "gzip": "Gzip", "lz4": "Lz4", "zlib": "Zlib"}[fmt]
                want = "iron: %s.%s with a level outside 1 to %d\n  level: %d\n" % (kind, name, high, level)
                check(code != 0 and err == want and out == "",
                      "%s %s at level %d: exit %d, %r" % (fmt, op, level, code, err))
        code, out, err = tool.run(fmt, "negative", packed, plain=True)
        check(code != 0 and err == "iron: CompressReader.read with a negative max_bytes\n  max_bytes: -1\n",
              "%s read(-1): exit %d, %r" % (fmt, code, err))


def tasks_and_embedded(tool, work, sets, paths):
    for fmt in FORMATS:
        packed = os.path.join(work, "tasks." + EXT[fmt])
        tool.out(fmt, "write", paths["text"], packed, chunk=1000)
        lines = as_lines(sets["text"])
        got = tool.out(fmt, "tasks", packed)
        check(got == "ok %d %d" % (lines.count(b"\n"), len(lines) - lines.count(b"\n")),
              "%s two tasks on one reader: %s" % (fmt, got))
        target = os.path.join(work, "embedded")
        got = tool.out(fmt, "embedded", paths["text"], target, chunk=999)
        data = sets["text"]
        size = os.path.getsize(target)
        want = "err Corrupt after %d of %d %d in %d" % (len(data), len(data), tool_hash(data), size)
        check(got == want, "%s archive inside a file: %s" % (fmt, got))
        inside = read(target)
        check(inside.startswith(b"head") and inside.endswith(b"tail"), fmt + ": the bytes around the archive")
        if fmt == "gzip":
            check(gzip.decompress(inside[4:-4]) == data, "gzip: the archive inside the file")
        if fmt == "zlib":
            check(zlib_strict(inside[4:-4]) == data, "zlib: the stream inside the file")


def web_refusal(ironc, work):
    """The web target refuses a program that imports compress, by name,
    before anything is compiled (a stand-in emcc answers the version
    question)."""
    if os.name == "nt":
        return
    stand_in = os.path.join(work, "emcc-stand-in")
    os.makedirs(stand_in)
    emcc = os.path.join(stand_in, "emcc")
    with open(emcc, "w") as f:
        f.write("#!/bin/sh\necho 'emcc (Emscripten gcc/clang-like replacement + linker emulating GNU ld) "
                "4.0.23 (0)'\n")
    os.chmod(emcc, 0o755)
    env = dict(os.environ, PATH=stand_in + os.pathsep + os.environ.get("PATH", ""))
    done = subprocess.run([ironc, "build", "--target=web", os.path.join(HERE, "compress_tool.iron"),
                           "-o", os.path.join(work, "web.html")], env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, timeout=600)
    err = done.stderr.decode("utf-8", "replace")
    check(done.returncode != 0 and "error[E0209]: the compress module is not available for the web target" in err,
          "web target: exit %d, %s" % (done.returncode, err[-300:]))


def lz4_buffers(ironc, work, env, extra_env, quick):
    """Lz4 on the program's own buffers, written in Iron, beside liblz4
    (lz4_buffers.iron). The digests are those of the blocks and frames that
    liblz4 1.10.0 writes for the same data (LZ4_compress_default and
    LZ4F_compressFrame)."""
    binary = os.path.join(work, "lz4_buffers")
    built = subprocess.run([ironc, "build", os.path.join(HERE, "lz4_buffers.iron"), "-o", binary],
                           env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
    if built.returncode != 0 or not os.path.exists(binary):
        check(False, "lz4_buffers builds: " + built.stdout.decode("utf-8", "replace"))
        return
    rounds = "3000" if quick else "30000"
    for args, expected in (
            (["edges"], "edges OK 5082 d4b2b43578c37878 c74576fb6e7bec68"),
            (["malformed"], "malformed OK"),
            (["fuzz", rounds, "1", os.path.join(HERE, "fixtures")], "fuzz OK " + rounds)):
        run = subprocess.run([binary, *args], env=dict(os.environ, **extra_env), stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, timeout=3000)
        said = run.stdout.decode("utf-8", "replace")
        check(run.returncode == 0 and said.startswith(expected),
              "lz4_buffers %s: status %d, %s" % (args[0], run.returncode, said[-2000:]))


def zlib_buffers(ironc, work, env, extra_env, quick, paths):
    """Zlib on the program's own buffers, written in Iron, beside the zlib
    behind Zlib.compress and Zlib.decompress (zlib_buffers.iron)."""
    binary = os.path.join(work, "zlib_buffers")
    built = subprocess.run([ironc, "build", os.path.join(HERE, "zlib_buffers.iron"), "-o", binary],
                           env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
    if built.returncode != 0 or not os.path.exists(binary):
        check(False, "zlib_buffers builds: " + built.stdout.decode("utf-8", "replace"))
        return
    rounds = "3000" if quick else "30000"
    far_rounds = "200" if quick else "1000"
    for args, expected in (
            (["edges"], "edges OK 2292"),
            (["malformed"], "malformed OK"),
            (["fuzz", rounds, "1"], "fuzz OK " + rounds),
            (["far", far_rounds, "1"], "far OK " + far_rounds),
            (["files", *(paths[name] for name in sorted(paths))], "files OK")):
        run = subprocess.run([binary, *args], env=dict(os.environ, **extra_env), stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, timeout=3000)
        said = run.stdout.decode("utf-8", "replace")
        check(run.returncode == 0 and said.rstrip("\n").split("\n")[-1].startswith(expected),
              "zlib_buffers %s: status %d, %s" % (args[0], run.returncode, said[-2000:]))


def checked_buffers(ironc, work, env):
    """Both programs as a debug build, where an integer overflow stops the
    program: the hashes and checksums wrap on purpose, and say so."""
    for name, modes in (("lz4_buffers", (["edges"], ["malformed"], ["fuzz", "500", "1", os.path.join(HERE, "fixtures")])),
                        ("zlib_buffers", (["edges"], ["malformed"], ["fuzz", "500", "1"], ["far", "30", "1"]))):
        binary = os.path.join(work, name + "_debug")
        built = subprocess.run([ironc, "build", "--debug", os.path.join(HERE, name + ".iron"), "-o", binary],
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
        if built.returncode != 0 or not os.path.exists(binary):
            check(False, name + " builds with --debug: " + built.stdout.decode("utf-8", "replace"))
            continue
        for args in modes:
            run = subprocess.run([binary, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=3000)
            said = run.stdout.decode("utf-8", "replace")
            check(run.returncode == 0 and said.rstrip("\n").split("\n")[-1].startswith(args[0] + " OK"),
                  "%s %s, debug build: status %d, %s" % (name, args[0], run.returncode, said[-2000:]))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = {a for a in sys.argv[1:] if a.startswith("--")}
    if len(args) != 1:
        print(__doc__)
        return 2
    ironc = os.path.abspath(args[0])
    quick = "--quick" in flags
    tools = {"zstd": find_tool("ZSTD", "zstd"), "gzip": find_tool("GZIP_TOOL", "gzip"),
             "lz4": find_tool("LZ4", "lz4"), "zlib": "Python's zlib " + zlib.ZLIB_RUNTIME_VERSION}
    work = tempfile.mkdtemp(prefix="iron-compress-")
    # A sweep writes each of its inputs to a scratch file, several
    # thousand small files in all: in memory where the system has such a
    # place, so that a slow or throttled disk does not decide how long
    # the test takes.
    global scratch_dir
    shm = "/dev/shm" if os.path.isdir("/dev/shm") and os.access("/dev/shm", os.W_OK) else None
    scratch_dir = tempfile.mkdtemp(prefix="iron-compress-", dir=shm)
    extra_env = {}
    try:
        binary = os.path.join(work, "compress_tool")
        print("reference tools: " + ", ".join("%s=%s" % (f, tools[f] or "none") for f in FORMATS), flush=True)
        env = dict(os.environ)
        if "--sanitize" in flags:
            env["IRON_CFLAGS"] = "-fsanitize=address,undefined -fno-sanitize-recover=undefined -g"
            extra_env["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"
            extra_env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        target = []
        windows = "--windows" in flags
        if windows:
            # The Windows build of the module, run under Wine with the
            # runtime bundle of this checkout (tests/windows/winrt.py).
            sys.path.insert(0, os.path.join(HERE, "..", "..", "windows"))
            import winrt
            from pathlib import Path
            cache = [a.split("=", 1)[1] for a in flags if a.startswith("--runtime-cache=")]
            missing = winrt.missing_wine()
            status = winrt.cannot_run(missing + " is not on PATH") if missing else \
                winrt.runtime(ironc, Path(cache[0]) if cache else None)
            if status is not None:
                return status
            binary += ".exe"
            env["IRON_RT_DIR"] = os.environ["IRON_RT_DIR"]
            target = ["--target=windows-x86_64"]
            extra_env["WINEDEBUG"] = os.environ.get("WINEDEBUG", "-all")
            extra_env["WINEPREFIX"] = os.environ.get("WINEPREFIX", os.path.join(work, "wine prefix"))
            quiet = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         env=dict(env, **extra_env))
            subprocess.run(["wineserver", "-p"], **quiet)
            subprocess.run(["wine", "wineboot", "--init"], timeout=600, **quiet)
        built = subprocess.run([ironc, "build", *target, os.path.join(HERE, "compress_tool.iron"), "-o", binary],
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
        if built.returncode != 0 or not os.path.exists(binary):
            print(built.stdout.decode("utf-8", "replace"))
            print("compress_ops FAILED: the tool does not build")
            return 1
        wrapper = []
        valgrind = shutil.which("valgrind") if "--valgrind" in flags else None
        if valgrind:
            wrapper = [valgrind, "-q", "--error-exitcode=97", "--leak-check=full",
                       "--errors-for-leak-kinds=definite,indirect"]
        tool = Tool(binary, [], extra_env, ["wine"] if windows else [])
        sets, paths = datasets(work, quick)
        stages = [
            ("fixtures", lambda: fixtures(tool, work)),
            ("round trips", lambda: round_trips(tool, tools, work, sets, paths, quick)),
            ("pipe", lambda: pipe_reader(tool, work, sets, paths)),
            ("failures", lambda: failures_are_values(tool, tools, work, sets, paths)),
            ("checksum kernels", lambda: checksum_kernels(tool, work)),
            ("random changes", lambda: random_changes(tool, work, sets, paths, 300 if quick else 3000)),
            ("whole buffers", lambda: whole_buffers(tool, work, quick)),
            ("closed and panics", lambda: closed_and_panics(tool, work, paths)),
            ("tasks and embedded", lambda: tasks_and_embedded(tool, work, sets, paths)),
            ("lz4 buffers", lambda: windows or lz4_buffers(ironc, work, env, extra_env, quick)),
            ("zlib buffers", lambda: windows or zlib_buffers(ironc, work, env, extra_env, quick, paths)),
            ("buffers, debug build", lambda: windows or "--sanitize" in flags or checked_buffers(ironc, work, env)),
            ("web target", lambda: web_refusal(ironc, work)),
        ]
        for label, stage in stages:
            before = checks
            stage()
            print("%s: %d checks" % (label, checks - before), flush=True)
        if valgrind:
            checked = Tool(binary, wrapper, extra_env, tool.launcher)
            fixtures(checked, work)
            small = {k: v for k, v in sets.items() if k in ("empty", "one", "text")}
            round_trips(checked, tools, work, small, paths, True)
            failures_are_values(checked, tools, work, sets, paths)
            tasks_and_embedded(checked, work, sets, paths)
    finally:
        if "--windows" in flags and shutil.which("wineserver"):
            stop = dict(env=dict(os.environ, **extra_env), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            subprocess.run(["wineserver", "-k"], **stop)
            subprocess.run(["wineserver", "-w"], timeout=600, **stop)
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(scratch_dir, ignore_errors=True)
    missing = [f for f in FORMATS if not tools[f]]
    note = "" if not missing else " (no reference tool for: %s)" % ", ".join(missing)
    if failures:
        print("compress_ops FAILED: %d of %d checks%s" % (len(failures), checks, note))
        return 1
    print("compress_ops OK: %d checks%s" % (checks, note))
    return 0


if __name__ == "__main__":
    sys.exit(main())
