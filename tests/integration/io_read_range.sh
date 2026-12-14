#!/usr/bin/env bash
# io_read_range.sh: IO.read_range reads a file one piece at a time (#1784).
#
#   1. Pieces: every (offset, max_bytes) over a small file gives the bytes
#      of that range; at or past the end it is "" with error 0; a negative
#      offset or size is 8002; a missing file 8000; a directory 8009.
#   2. Lines across pieces: a program that reads a text file in pieces of
#      7 bytes and carries the unfinished line over sees the same lines as
#      IO.read_lines.
#   3. A file larger than a String and than memory: a 6 GiB sparse file is
#      walked in 64 MiB pieces; the marks written at 0, 4 GiB + 5 and the
#      last byte are found at those offsets, and the peak resident size
#      stays under 256 MiB (Linux only: sparse files and /proc).
#
# Usage: io_read_range.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d -t iron-io-range-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

cat > pieces.iron <<'IRON'
import io

func main(args: [String]) {
    val path = args[0]
    val text = "0123456789abcdefghijklmnopqrstuvwxyz"
    IO.write_bytes(path, text)
    var wrong = 0
    for offset in range(40) {
        for size in range(40) {
            val r = IO.read_range(path, offset, size)
            if r.error != 0 or r.data != text.byte_slice(offset, offset + size) {
                wrong += 1
            }
        }
    }
    println("pieces wrong {wrong}")
    val all = IO.read_range(path, 0, 9000000000)
    println("all {all.error} {all.data == text}")
    val past = IO.read_range(path, 36, 10)
    val far = IO.read_range(path, 9000000000, 10)
    println("past {past.error} {past.data.byte_len()} {far.error} {far.data.byte_len()}")
    println("bad {IO.read_range(path, -1, 10).error} {IO.read_range(path, 0, -1).error} {IO.read_range(path + ".missing", 0, 10).error} {IO.read_range(args[1], 0, 10).error} {IO.read_range("", 0, 10).error}")

    -- lines across pieces
    var body = StringBuilder.new()
    for i in range(500) {
        body.push_str("line {i} ")
        body.push_str("x".repeat(i % 23))
        body.push_str("\n")
    }
    body.push_str("the last line has no newline")
    IO.write_bytes(path, body.finish())
    val want = IO.read_lines(path)
    var got: [String] = []
    var carry = ""
    var offset = 0
    while true {
        val piece = IO.read_range(path, offset, 7)
        if piece.error != 0 or piece.data.byte_len() == 0 {
            break
        }
        offset += piece.data.byte_len()
        val parts = (carry + piece.data).split("\n")
        for i in range(parts.len() - 1) {
            got.push(parts[i])
        }
        carry = parts[parts.len() - 1]
    }
    if carry != "" {
        got.push(carry)
    }
    var same = got.len() == want.len()
    if same {
        for i in range(want.len()) {
            if got[i] != want[i] {
                same = false
            }
        }
    }
    println("lines {want.len()} {same}")
    IO.delete_file(path)
}
IRON
"${IRONC}" build pieces.iron -o pieces >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
./pieces "${WORK}/small.txt" "${WORK}" > out.txt
cat > want.txt <<'WANT'
pieces wrong 0
all 0 true
past 0 0 0 0
bad 8002 8002 8000 8009 8002
lines 501 true
WANT
diff -u want.txt out.txt || { echo "FAIL: pieces"; exit 1; }

if [ "$(uname -s)" = "Linux" ] && [ -r /proc/self/status ]; then
    cat > walk.iron <<'IRON'
import io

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
    val piece_bytes = 67108864
    var offset = 0
    var marks = ""
    var pieces = 0
    while true {
        val piece = IO.read_range(args[0], offset, piece_bytes)
        if piece.error != 0 {
            println("error {piece.error} at {offset}")
            return
        }
        val n = piece.data.byte_len()
        if n == 0 {
            break
        }
        val b = piece.data.bytes()
        -- the marks are the only bytes that are not zero
        var i = 0
        while i < n {
            val word = b.load_u64_le_or(i, UInt8(0))
            if word != UInt64(0) {
                for j in range(8) {
                    if i + j < n and b[i + j] != UInt8(0) {
                        marks += "{offset + i + j}:{b[i + j]} "
                    }
                }
            }
            i += 8
        }
        offset += n
        pieces += 1
    }
    println("bytes {offset} pieces {pieces}")
    println("marks {marks}")
    println("flat {peak_kib() < 262144}")
    val whole = IO.read_bytes(args[0], 9000000000)
    println("whole {whole.error}")
}
IRON
    "${IRONC}" build --release walk.iron -o walk >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
    truncate -s 6442450944 huge.bin
    printf 'A' | dd of=huge.bin bs=1 seek=0 conv=notrunc status=none
    printf 'B' | dd of=huge.bin bs=1 seek=4294967301 conv=notrunc status=none
    printf 'C' | dd of=huge.bin bs=1 seek=6442450943 conv=notrunc status=none
    ./walk huge.bin > out.txt
    cat > want.txt <<'WANT'
bytes 6442450944 pieces 96
marks 0:65 4294967301:66 6442450943:67 
flat true
whole 8003
WANT
    diff -u want.txt out.txt || { echo "FAIL: walk"; exit 1; }
fi
echo "io_read_range OK"
