#!/usr/bin/env bash
# io_whole_file_read.sh: what IO.read_text / IO.read_bytes / IO.write_text
# do at the edges a backtester reaches (#1784).
#
#   1. A file is held once in memory while it is read: the peak resident
#      size of a program that reads a 256 MiB file stays under 1.5 times the
#      file (it was 2 times: a buffer, then a copy into the String).
#   2. A file a String cannot hold (4 GiB or more: the length of a String is
#      32 bits) is error 8003 whatever max_bytes says, before any memory is
#      taken. It used to be read whole and returned with the low 32 bits of
#      its length.
#   3. A file whose reported size is 0 but that has contents (/proc) is read
#      to its end. It used to read as "" with error 0.
#      A file that reports more than it holds (/sys) is read to its end
#      too. It used to be error 8004.
#   4. A write that fails on a full disk reports the bytes that reached the
#      file (0 on /dev/full), not what stdio had buffered.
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

-- The peak resident size of this process in KiB (VmHWM of /proc/self/status).
func peak_kib() -> Int {
    val status = IO.read_text("/proc/self/status", 1048576)
    for line in status.data.split("\n") {
        if line.starts_with("VmHWM:") {
            return line.replace("VmHWM:", "").replace("kB", "").trim().to_int()
        }
    }
    return -1
}

func main(args: [String]) {
    val status = IO.read_text("/proc/self/status", 1048576)
    println("proc {status.error} {status.data.contains("VmHWM:")} {status.data.byte_len() > 100}")
    val small = IO.read_text("/proc/self/status", 10)
    println("proc-limit {small.error} {small.data.byte_len()}")

    -- args[3]: a /sys file whose reported size is larger than its contents,
    -- or "" when this machine has none.
    if args[3] == "" {
        println("sys 0 true")
    } else {
        val sys = IO.read_text(args[3], 1048576)
        println("sys {sys.error} {sys.data.byte_len() > 0 and sys.data.byte_len() < 4096}")
    }

    val before = peak_kib()
    val big = IO.read_bytes(args[0], 1073741824)
    val after = peak_kib()
    println("big {big.error} {big.data.byte_len()} {big.data.byte_at(268435455)}")
    val grew = after - before
    -- 256 MiB is 262144 KiB; two copies would be 524288 KiB.
    println("held-once {grew > 200000 and grew < 393216}")

    val huge = IO.read_bytes(args[1], 9000000000)
    println("huge {huge.error} {huge.error_message} {huge.data.byte_len()} {peak_kib() - after < 65536}")
    val edge = IO.read_bytes(args[2], 9000000000)
    println("edge {edge.error} {edge.data.byte_len()}")
    println("simple-huge {IO.read_file(args[1]).byte_len()}")

    val full = IO.write_text("/dev/full", "hello")
    println("full {full.error} {full.bytes}")
    val full_big = IO.write_bytes("/dev/full", "x".repeat(300000))
    println("full-big {full_big.error} {full_big.bytes}")
    val full_append = IO.append_text("/dev/full", "hello")
    println("full-append {full_append.error} {full_append.bytes}")
}
IRON

# Sparse files: no disk space is used and reading them yields zero bytes.
truncate -s 268435456 big.bin
printf 'Z' | dd of=big.bin bs=1 seek=268435455 conv=notrunc status=none
truncate -s 5368709120 huge.bin
# One byte more than a String holds (4 GiB - 2).
truncate -s 4294967295 edge.bin

"${IRONC}" build probe.iron -o probe >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
SYS_FILE=""
for candidate in /sys/kernel/mm/transparent_hugepage/enabled /sys/kernel/ostype /sys/power/state; do
    if [ -r "${candidate}" ] && [ "$(stat -c %s "${candidate}")" = "4096" ] \
        && [ "$(wc -c < "${candidate}")" -gt 0 ] && [ "$(wc -c < "${candidate}")" -lt 4096 ]; then
        SYS_FILE="${candidate}"
        break
    fi
done
./probe big.bin huge.bin edge.bin "${SYS_FILE}" > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: the program stopped"; exit 1; }

cat > want.txt <<'WANT'
proc 0 true true
proc-limit 8003 0
sys 0 true
big 0 268435456 90
held-once true
huge 8003 file exceeds byte limit 0 true
edge 8003 0
simple-huge 0
full 8005 0
full-big 8005 0
full-append 8005 0
WANT

if ! diff -u want.txt out.txt; then
    echo "FAIL: output differs"
    exit 1
fi
echo "io_whole_file_read OK"
