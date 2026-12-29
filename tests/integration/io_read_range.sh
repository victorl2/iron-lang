#!/usr/bin/env bash
# io_read_range.sh: IO.read_range reads a file one piece at a time (#1851).
#
#   1. Pieces: every (offset, max_bytes) over a small file is Ok with the
#      bytes of that range; at or past the end it is Ok(""); a max_bytes
#      above what a String holds is the rest of the file.
#   2. Failures are the IOError of a whole read: NotFound, IsDirectory,
#      InvalidPath, PermissionDenied, each with the path.
#   3. A negative offset or max_bytes stops the program with a message
#      naming the argument and its value (text and JSON forms).
#   4. Lines across pieces: a program that reads a text file in pieces of
#      7 bytes and carries the unfinished line over sees the same lines as
#      IO.read_lines.
#   5. Linux: a /proc file (reported size 0) is read in pieces; a pipe is
#      read from offset 0 and is Other(path, ESPIPE, ...) from any other
#      offset.
#   6. Linux: a file larger than a String and than memory. A 6 GiB sparse
#      file is walked in 64 MiB pieces; the marks written at 0, 4 GiB + 5
#      and the last byte are found at those offsets, and the peak resident
#      size stays under 256 MiB. A whole read of that file is TooLarge.
#
# Usage: io_read_range.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d -t iron-io-range-XXXXXX)"
trap 'chmod -R u+rw "${WORK}" 2>/dev/null; rm -rf "${WORK}"' EXIT
cd "${WORK}"

cat > describe.txt <<'IRON'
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

-- "ok" and the piece, or the error.
func show(r: Result[String, IOError]) -> String {
    match r {
        Result.Ok(data) -> { return "ok [{data}]" }
        Result.Err(e) -> { return describe(e) }
    }
}
IRON

{ printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > pieces.iron

func main(args: [String]) {
    val path = "small.txt"
    val text = "0123456789abcdefghijklmnopqrstuvwxyz"
    IO.write_file(path, text).expect("the small file is written")
    var wrong = 0
    for offset in range(40) {
        for size in range(40) {
            val want = text.byte_slice(min(offset, 36), min(offset + size, 36))
            match IO.read_range(path, offset, size) {
                Result.Ok(piece) -> {
                    if piece != want { wrong += 1 }
                }
                Result.Err(_) -> { wrong += 1 }
            }
        }
    }
    println("pieces wrong {wrong}")
    println("all {show(IO.read_range(path, 0, 9000000000))}")
    println("tail {show(IO.read_range(path, 30, 9223372036854775807))}")
    println("at-end {show(IO.read_range(path, 36, 10))}")
    println("past {show(IO.read_range(path, 9000000000, 10))}")
    println("beyond {show(IO.read_range(path, 4611686018427387904, 10))}")
    println("far {show(IO.read_range(path, 9223372036854775807, 10))}")
    println("far-less {show(IO.read_range(path, 9223372036854775800, 10))}")
    println("none {show(IO.read_range(path, 3, 0))}")
    -- a piece with zero bytes and bytes that are not text
    IO.write_file("binary.bin", "a\0b" + String.from_byte(255) + "c").expect("the binary file is written")
    match IO.read_range("binary.bin", 1, 3) {
        Result.Ok(piece) -> { println("binary {piece.byte_len()} {piece.byte_at(0)} {piece.byte_at(1)} {piece.byte_at(2)}") }
        Result.Err(e) -> { println("binary {describe(e)}") }
    }

    println("missing {show(IO.read_range("no-such-file.bin", 0, 10))}")
    println("missing-far {show(IO.read_range("no-such-file.bin", 100, 10))}")
    println("directory {show(IO.read_range(".", 0, 10))}")
    println("directory-far {show(IO.read_range(".", 5, 10))}")
    println("empty-path {show(IO.read_range("", 0, 10))}")
    println("zero-path {IO.read_range("small.txt\0x", 0, 10).is_err()}")
    println("under-file {show(IO.read_range("small.txt/x", 0, 10))}")
    println("locked {show(IO.read_range("locked.bin", 2, 10))}")
    -- an error does not stay behind: the next read is a success
    println("after {show(IO.read_range(path, 34, 10))}")

    -- lines across pieces
    var body = StringBuilder.new()
    for i in range(500) {
        body.push_str("line {i} ")
        body.push_str("x".repeat(i % 23))
        body.push_str("\n")
    }
    body.push_str("the last line has no newline")
    IO.write_file("lines.txt", body.finish()).expect("the text file is written")
    var want: [String] = []
    match IO.read_lines("lines.txt") {
        Result.Ok(lines) -> {
            for line in lines { want.push(line) }
        }
        Result.Err(e) -> { println("read_lines {describe(e)}") }
    }
    var got: [String] = []
    var carry = ""
    var offset = 0
    var failed = false
    while true {
        match IO.read_range("lines.txt", offset, 7) {
            Result.Ok(piece) -> {
                if piece.byte_len() == 0 { break }
                offset += piece.byte_len()
                val parts = (carry + piece).split("\n")
                for i in range(parts.len() - 1) {
                    got.push(parts[i])
                }
                carry = parts[parts.len() - 1]
            }
            Result.Err(e) -> {
                println("lines {describe(e)}")
                failed = true
                break
            }
        }
    }
    if carry != "" {
        got.push(carry)
    }
    var same = not failed and got.len() == want.len()
    if same {
        for i in range(want.len()) {
            if got[i] != want[i] {
                same = false
            }
        }
    }
    println("lines {want.len()} {offset} {same}")
}
IRON

cat > negative.iron <<'IRON'
import io

func main(args: [String]) {
    var offset = 0
    var size = 4
    if args[0] == "offset" { offset = -3 }
    if args[0] == "size" { size = -1 }
    println("before")
    println("{IO.read_range("small.txt", offset, size).is_ok()}")
}
IRON

printf 'secret' > locked.bin
chmod 000 locked.bin

"${IRONC}" build pieces.iron -o pieces >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
./pieces > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: the program stopped"; exit 1; }
cat > want.txt <<'WANT'
pieces wrong 0
all ok [0123456789abcdefghijklmnopqrstuvwxyz]
tail ok [uvwxyz]
at-end ok []
past ok []
beyond ok []
far ok []
far-less ok []
none ok []
binary 3 0 98 255
missing NotFound(no-such-file.bin)
missing-far NotFound(no-such-file.bin)
directory IsDirectory(.)
directory-far IsDirectory(.)
empty-path InvalidPath()
zero-path true
under-file NotDirectory(small.txt/x)
WANT
if [ "$(id -u)" = "0" ]; then
    printf 'locked ok [cret]\n' >> want.txt
else
    printf 'locked PermissionDenied(locked.bin)\n' >> want.txt
fi
# The offsets add up to the size the system reports for the text file.
printf 'after ok [yz]\nlines 501 %d true\n' "$(wc -c < lines.txt)" >> want.txt
diff -u want.txt out.txt || { echo "FAIL: pieces"; exit 1; }

# A negative offset or size stops the program, after its earlier output.
"${IRONC}" build negative.iron -o negative >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
[ "$(./negative none 2>&1)" = "$(printf 'before\ntrue')" ] || { echo "FAIL: negative none"; exit 1; }
for kind in offset size; do
    status=0
    ./negative "${kind}" > out.txt 2> err.txt || status=$?
    [ "${status}" -ne 0 ] || { echo "FAIL: a negative ${kind} did not stop the program"; exit 1; }
    [ "$(cat out.txt)" = "before" ] || { cat out.txt; echo "FAIL: negative ${kind}: output"; exit 1; }
done
./negative offset 2> err.txt >/dev/null || true
printf 'iron: IO.read_range with a negative offset\n  offset: -3\n' > want.txt
diff -u want.txt err.txt || { echo "FAIL: negative offset message"; exit 1; }
./negative size 2> err.txt >/dev/null || true
printf 'iron: IO.read_range with a negative max_bytes\n  max_bytes: -1\n' > want.txt
diff -u want.txt err.txt || { echo "FAIL: negative size message"; exit 1; }
IRON_PANIC_FORMAT=json ./negative offset 2> err.txt >/dev/null || true
printf '{"panic":"read_range_negative","argument":"offset","value":-3}\n' > want.txt
diff -u want.txt err.txt || { echo "FAIL: negative offset JSON message"; exit 1; }

if [ "$(uname -s)" = "Linux" ] && [ -r /proc/self/status ]; then
    { printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > special.iron

func main(args: [String]) {
    -- /proc/version reports size 0 and does not change while the system runs.
    val whole = IO.read_file("/proc/version").expect("/proc/version is readable")
    var joined = ""
    var offset = 0
    while true {
        val piece = IO.read_range("/proc/version", offset, 5).expect("a piece of /proc/version")
        if piece.byte_len() == 0 { break }
        offset += piece.byte_len()
        joined += piece
    }
    println("proc {whole.byte_len() > 10} {joined == whole}")
    println("proc-all {IO.read_range("/proc/version", 0, 1048576).value_or("") == whole}")
    -- args[0]: a pipe with "abcdef" waiting in it.
    println("pipe {show(IO.read_range(args[0], 0, 4))}")
    println("pipe-far {show(IO.read_range(args[0], 2, 4))}")
}
IRON
    "${IRONC}" build special.iron -o special >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
    mkfifo pipe
    # The script holds the pipe open for reading and writing, so that no
    # open and no close in the program waits for another process, and six
    # bytes wait in it. The first call takes four and leaves two.
    exec 3<>pipe
    printf 'abcdef' >&3
    status=0
    timeout 60 ./special pipe > out.txt 2> err.txt || status=$?
    exec 3>&-
    [ "${status}" -eq 0 ] || { cat out.txt err.txt; echo "FAIL: special stopped (${status})"; exit 1; }
    cat > want.txt <<'WANT'
proc true true
proc-all true
pipe ok [abcd]
pipe-far Other(pipe, 29, Illegal seek)
WANT
    diff -u want.txt out.txt || { echo "FAIL: special"; exit 1; }

    { printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > walk.iron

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

-- The offsets and values of the bytes of `piece` that are not zero.
func marks_of(piece: String, offset: Int) -> String {
    var marks = ""
    val n = piece.byte_len()
    val b = piece.bytes()
    var i = 0
    while i < n {
        if b.load_u64_le_or(i, UInt8(0)) != UInt64(0) {
            for j in range(8) {
                if i + j < n and b[i + j] != UInt8(0) {
                    marks += "{offset + i + j}:{b[i + j]} "
                }
            }
        }
        i += 8
    }
    return marks
}

func main(args: [String]) {
    val piece_bytes = 67108864
    var offset = 0
    var marks = ""
    var pieces = 0
    while true {
        match IO.read_range(args[0], offset, piece_bytes) {
            Result.Ok(piece) -> {
                if piece.byte_len() == 0 { break }
                marks += marks_of(piece, offset)
                offset += piece.byte_len()
                pieces += 1
            }
            Result.Err(e) -> {
                println("error {describe(e)} at {offset}")
                return
            }
        }
    }
    println("bytes {offset} pieces {pieces}")
    println("marks {marks}")
    println("flat {peak_kib() < 262144}")
    -- the last 16 bytes, without reading what is before them
    match IO.read_range(args[0], 6442450928, 100) {
        Result.Ok(piece) -> { println("last {piece.byte_len()} {piece.byte_at(15)}") }
        Result.Err(e) -> { println("last {describe(e)}") }
    }
    match IO.read_file_max(args[0], 9000000000) {
        Result.Ok(data) -> { println("whole ok {data.byte_len()}") }
        Result.Err(e) -> { println("whole {describe(e)}") }
    }
}
IRON
    "${IRONC}" build --release walk.iron -o walk >build.log 2>&1 || { cat build.log; echo "FAIL: build"; exit 1; }
    # Sparse: no disk space is used and reading it yields zero bytes.
    truncate -s 6442450944 huge.bin
    printf 'A' | dd of=huge.bin bs=1 seek=0 conv=notrunc status=none
    printf 'B' | dd of=huge.bin bs=1 seek=4294967301 conv=notrunc status=none
    printf 'C' | dd of=huge.bin bs=1 seek=6442450943 conv=notrunc status=none
    ./walk huge.bin > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: walk stopped"; exit 1; }
    cat > want.txt <<'WANT'
bytes 6442450944 pieces 96
marks 0:65 4294967301:66 6442450943:67 
flat true
last 16 67
whole TooLarge(huge.bin, 4294967294)
WANT
    diff -u want.txt out.txt || { echo "FAIL: walk"; exit 1; }
fi
echo "io_read_range OK"
