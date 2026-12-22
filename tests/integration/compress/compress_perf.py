#!/usr/bin/env python3
"""compress_perf.py: streaming decode beside the reference tools (#2694).

Not part of the suite: a performance check, run by hand on an idle machine
(scripts/perf_manual.sh -- -R compress_perf). It writes a file of market
data rows (SIZE_MB, 256 by default), compresses it with the zstd, gzip
and lz4 tools, and for each format compares

    the tool:   <tool> -d -c archive > /dev/null
    Iron:       a reader, read(1 MiB) to the end, counting bytes
    Iron:       the same by read_line

by the processor time of the process (user and system, the least of three
runs), which a busy machine disturbs less than the clock. It prints the
times and the ratio. With IRON_PERF_ASSERT=1 a ratio of reading in pieces
over LIMIT (3 by default) fails the check.

Usage: compress_perf.py IRONC_BIN [SIZE_MB] [LIMIT]
Exit status: 0 passed, 1 failed, 77 a reference tool is missing.
"""
import os
import random
import resource
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXT = {"zstd": "zst", "gzip": "gz", "lz4": "lz4"}


def cpu(cmd, env=None):
    """(seconds of processor time, stdout) of the command, the least of three."""
    best, out = None, b""
    for _ in range(3):
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
        done = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        if done.returncode != 0:
            raise RuntimeError("%s: exit %d: %s" % (cmd[0], done.returncode, done.stderr[-300:]))
        used = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
        if best is None or used < best:
            best, out = used, done.stdout
    return best, out


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    size_mb = int(sys.argv[2]) if len(sys.argv) > 2 else 256
    limit = float(sys.argv[3]) if len(sys.argv) > 3 else 3.0
    tools = {"zstd": os.environ.get("ZSTD") or shutil.which("zstd"),
             "gzip": os.environ.get("GZIP_TOOL") or shutil.which("gzip"),
             "lz4": os.environ.get("LZ4") or shutil.which("lz4")}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        print("compress_perf SKIPPED: no reference tool for " + ", ".join(missing))
        return 77
    work = tempfile.mkdtemp(prefix="iron-compress-perf-")
    failed = False
    try:
        binary = os.path.join(work, "compress_tool")
        subprocess.run([ironc, "build", "--release", os.path.join(HERE, "compress_tool.iron"), "-o", binary],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        plain = os.path.join(work, "bars.csv")
        rng = random.Random(1)
        lines = 0
        with open(plain, "wb") as f:
            block = []
            price = 105000
            written = 0
            while written < size_mb * 1024 * 1024:
                price += rng.randrange(-4, 5)
                row = b"%d,ESM0,%d.%02d,%d.%02d,%d\n" % (1275868800 + lines, price // 100, price % 100,
                                                         (price + 25) // 100, (price + 25) % 100,
                                                         rng.randrange(1, 500))
                block.append(row)
                written += len(row)
                lines += 1
                if len(block) == 50000:
                    f.write(b"".join(block))
                    block = []
            f.write(b"".join(block))
        size = os.path.getsize(plain)
        print("data: %d bytes, %d lines" % (size, lines))
        for fmt in ("zstd", "gzip", "lz4"):
            archive = os.path.join(work, "bars.csv." + EXT[fmt])
            with open(archive, "wb") as out:
                subprocess.run([tools[fmt], "-c", plain], stdout=out, stderr=subprocess.PIPE, check=True)
            reference, _ = cpu([tools[fmt], "-d", "-c", archive])
            env = dict(os.environ, CZ_FORMAT=fmt, CZ_IN=archive, CZ_CHUNK=str(1 << 20))
            pieces, out = cpu([binary], dict(env, CZ_OP="count"))
            if out.decode().strip() != "ok %d" % size:
                print("FAIL: %s count gave %r" % (fmt, out))
                failed = True
            by_lines, out = cpu([binary], dict(env, CZ_OP="lines", CZ_OUT=os.devnull))
            if out.decode().strip() != "ok %d" % lines:
                print("FAIL: %s lines gave %r" % (fmt, out))
                failed = True
            ratio = pieces / reference if reference > 0 else 0.0
            print("%-5s archive %10d bytes   tool %6.2f s   read %6.2f s (%.2f x)   read_line %6.2f s"
                  % (fmt, os.path.getsize(archive), reference, pieces, ratio, by_lines))
            if os.environ.get("IRON_PERF_ASSERT") == "1" and ratio > limit:
                print("FAIL: %s reads in pieces at %.2f times the tool (limit %.1f)" % (fmt, ratio, limit))
                failed = True
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("compress_perf FAILED" if failed else "compress_perf OK")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
