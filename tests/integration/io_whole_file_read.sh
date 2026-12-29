#!/usr/bin/env bash
# io_whole_file_read.sh: what IO.read_file / IO.read_file_max / IO.write_file
# do at the edges a backtester reaches (#1784), and the IOError each
# failure is.
#
#   1. A file is held once in memory while it is read: the peak resident
#      size of a program that reads a 256 MiB file stays under 1.5 times the
#      file (it was 2 times: a buffer, then a copy into the String).
#   2. A file larger than max_bytes is IOError.TooLarge carrying max_bytes.
#      A file a String cannot hold (4 GiB or more: the length of a String is
#      32 bits) is TooLarge carrying what a String holds, whatever max_bytes
#      says and without one, before any memory is taken. It used to be read
#      whole and returned with the low 32 bits of its length.
#   3. A file whose reported size is 0 but that has contents (/proc) is read
#      to its end. It used to read as "" with no error.
#      A file that reports more than it holds (/sys) is read to its end
#      too. It used to be an error.
#   4. A write that fails on a full disk is IOError.DiskFull carrying the
#      bytes that reached the file (0 on /dev/full), not what stdio had
#      buffered.
#   5. A missing file is NotFound, a directory is IsDirectory and a file
#      the user may not read or write is PermissionDenied, each carrying
#      the path.
#
# Linux only: it needs /proc, /dev/full and sparse files. Elsewhere it
# prints the OK line and exits.
#
# Usage: io_whole_file_read.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
if [ "$(uname -s)" != "Linux" ] || [ ! -r /proc/self/status ] || [ ! -e /dev/full ]; then
    echo "io_whole_file_read OK (skipped: needs Linux /proc and /dev/full)"
    exit 0
fi

WORK="$(mktemp -d -t iron-io-whole-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

cat > probe.iron <<'IRON'
import io

func describe(e: IOError) -> String {
    match e {
        IOError.NotFound(path) -> { return "NotFound({path})" }
        IOError.PermissionDenied(path) -> { return "PermissionDenied({path})" }
        IOError.IsDirectory(path) -> { return "IsDirectory({path})" }
        IOError.NotDirectory(path) -> { return "NotDirectory({path})" }
        IOError.AlreadyExists(path) -> { return "AlreadyExists({path})" }
        IOError.InvalidPath(path) -> { return "InvalidPath({path})" }
        IOError.TooLarge(path, limit) -> { return "TooLarge({path}, {limit})" }
        IOError.DiskFull(path, written) -> { return "DiskFull({path}, {written})" }
        IOError.Closed(path) -> { return "Closed({path})" }
        IOError.Changed(path) -> { return "Changed({path})" }
        IOError.Unsupported(path) -> { return "Unsupported({path})" }
        IOError.Other(path, number, message) -> { return "Other({path}, {number}, {message})" }
    }
}

-- "ok" and the number of bytes read, or the error.
func size(r: Result[String, IOError]) -> String {
    match r {
        Result.Ok(data) -> { return "ok {data.byte_len()}" }
        Result.Err(e) -> { return describe(e) }
    }
}

func done(r: Result[Void, IOError]) -> String {
    match r {
        Result.Ok(_) -> { return "ok" }
        Result.Err(e) -> { return describe(e) }
    }
}

-- The peak resident size of this process in KiB (VmHWM of /proc/self/status).
func peak_kib() -> Int {
    val status = IO.read_file_max("/proc/self/status", 1048576).expect("/proc/self/status is readable")
    for line in status.split("\n") {
        if line.starts_with("VmHWM:") {
            return line.replace("VmHWM:", "").replace("kB", "").trim().to_int().expect("VmHWM is a number of kB")
        }
    }
    return -1
}

func main(args: [String]) {
    val status = IO.read_file("/proc/self/status")
    val text = status.value_or("")
    println("proc {status.is_ok()} {text.contains("VmHWM:")} {text.byte_len() > 100}")
    println("proc-limit {size(IO.read_file_max("/proc/self/status", 10))}")
    match IO.read_lines("/proc/self/status") {
        Result.Ok(lines) -> { println("proc-lines {lines.len() > 10}") }
        Result.Err(e) -> { println("proc-lines {describe(e)}") }
    }

    -- args[3]: a /sys file whose reported size is larger than its contents,
    -- or "" when this machine has none.
    if args[3] == "" {
        println("sys true true")
    } else {
        val sys = IO.read_file_max(args[3], 1048576)
        val sys_text = sys.value_or("")
        println("sys {sys.is_ok()} {sys_text.byte_len() > 0 and sys_text.byte_len() < 4096}")
    }

    val before = peak_kib()
    match IO.read_file_max(args[0], 1073741824) {
        Result.Ok(big) -> {
            val after_big = peak_kib()
            println("big ok {big.byte_len()} {big.byte_at(268435455)}")
            val grew = after_big - before
            -- 256 MiB is 262144 KiB; two copies would be 524288 KiB.
            println("held-once {grew > 200000 and grew < 393216}")
        }
        Result.Err(e) -> { println("big {describe(e)}") }
    }
    -- One byte under the size of the file: refused with that limit.
    println("big-limit {size(IO.read_file_max(args[0], 268435455))}")
    println("big-exact {size(IO.read_file_max(args[0], 268435456))}")

    val after = peak_kib()
    println("huge {size(IO.read_file_max(args[1], 9000000000))} {peak_kib() - after < 65536}")
    println("edge {size(IO.read_file_max(args[2], 9000000000))}")
    println("simple-huge {size(IO.read_file(args[1]))}")
    println("lines-huge {IO.read_lines(args[1]).is_err()} {peak_kib() - after < 65536}")

    println("full {done(IO.write_file("/dev/full", "hello"))}")
    println("full-big {done(IO.write_file("/dev/full", "x".repeat(300000)))}")
    println("full-append {done(IO.append_file("/dev/full", "hello"))}")
    println("full-empty {done(IO.write_file("/dev/full", ""))}")
    match IO.copy_file("/proc/self/status", "/dev/full", true) {
        Result.Ok(bytes) -> { println("full-copy ok {bytes}") }
        Result.Err(e) -> { println("full-copy {describe(e)}") }
    }

    println("missing {size(IO.read_file("no-such-file.bin"))}")
    println("missing-limit {size(IO.read_file_max("no-such-file.bin", 10))}")
    println("directory {size(IO.read_file("."))}")
    -- args[4]: a file without read or write permission.
    println("unreadable {size(IO.read_file(args[4]))}")
    println("unwritable {done(IO.write_file(args[4], "x"))} {done(IO.append_file(args[4], "x"))}")
}
IRON

# Sparse files: no disk space is used and reading them yields zero bytes.
truncate -s 268435456 big.bin
printf 'Z' | dd of=big.bin bs=1 seek=268435455 conv=notrunc status=none
truncate -s 5368709120 huge.bin
# One byte more than a String holds (4 GiB - 2).
truncate -s 4294967295 edge.bin
# No permission to read or write (the superuser reads and writes it anyway).
printf 'secret' > locked.bin
chmod 000 locked.bin

"${IRONC}" build probe.iron -o probe >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
SYS_FILE=""
for candidate in /sys/kernel/mm/transparent_hugepage/enabled /sys/kernel/ostype /sys/power/state; do
    if [ -r "${candidate}" ] && [ "$(stat -c %s "${candidate}")" = "4096" ] \
        && [ "$(wc -c < "${candidate}")" -gt 0 ] && [ "$(wc -c < "${candidate}")" -lt 4096 ]; then
        SYS_FILE="${candidate}"
        break
    fi
done
./probe big.bin huge.bin edge.bin "${SYS_FILE}" locked.bin > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: the program stopped"; exit 1; }

cat > want.txt <<'WANT'
proc true true true
proc-limit TooLarge(/proc/self/status, 10)
proc-lines true
sys true true
big ok 268435456 90
held-once true
big-limit TooLarge(big.bin, 268435455)
big-exact ok 268435456
huge TooLarge(huge.bin, 4294967294) true
edge TooLarge(edge.bin, 4294967294)
simple-huge TooLarge(huge.bin, 4294967294)
lines-huge true true
full DiskFull(/dev/full, 0)
full-big DiskFull(/dev/full, 0)
full-append DiskFull(/dev/full, 0)
full-empty ok
full-copy DiskFull(/dev/full, 0)
missing NotFound(no-such-file.bin)
missing-limit NotFound(no-such-file.bin)
directory IsDirectory(.)
WANT
if [ "$(id -u)" = "0" ]; then
    printf 'unreadable ok 6\nunwritable ok ok\n' >> want.txt
else
    printf 'unreadable PermissionDenied(locked.bin)\nunwritable PermissionDenied(locked.bin) PermissionDenied(locked.bin)\n' >> want.txt
fi

if ! diff -u want.txt out.txt; then
    echo "FAIL: output differs"
    exit 1
fi
echo "io_whole_file_read OK"
