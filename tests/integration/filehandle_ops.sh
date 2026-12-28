#!/usr/bin/env bash
# filehandle_ops.sh: reading, writing and positioning through an open
# FileHandle, and reading lines (#2209).
#
#   1. The four OpenModes and every operation on a small file: read,
#      read_at, write, write_at, seek, position, size, truncate, sync.
#   2. Failures are IOErrors that keep the path the file was opened with:
#      a file that does not exist, a directory, a write through a handle
#      opened for reading, a read through one opened for writing, any
#      operation after close(). An error does not stay behind.
#   3. A negative count, offset or size, and write_at on a handle opened
#      with OpenMode.Append, stop the program with a message (text and
#      JSON forms).
#   4. LineReader gives the lines IO.read_lines gives: "\n" and "\r\n",
#      empty lines, a line longer than one piece, a last line with no
#      line ending, an empty file.
#   5. An open file is held through the `shared FileHandle` that open
#      gives: a function returns it, an object and a list keep it, a
#      LineReader is given it (`LineReader.new(h)`), a close through one
#      reference closes it for all, two tasks read through one handle and
#      one closes it under the other. Each file is closed exactly once (no
#      descriptor is left open; no error under valgrind when it is
#      installed). An operation on a closed handle is IOError.Closed.
#   6. Linux: a /proc file, a pipe (a read gives what is there; it has no
#      position), a full device (DiskFull with the path).
#   7. Linux: a 6 GiB sparse file walked through one handle in 64 MiB
#      pieces in flat memory; seek, read_at and write_at past 4 GiB.
#
# Usage: filehandle_ops.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d -t iron-fh-ops-XXXXXX)"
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

func done(r: Result[Void, IOError]) -> String {
    match r {
        Result.Ok(_) -> { return "ok" }
        Result.Err(e) -> { return describe(e) }
    }
}

func count(r: Result[Int, IOError]) -> String {
    match r {
        Result.Ok(n) -> { return "ok {n}" }
        Result.Err(e) -> { return describe(e) }
    }
}

func opened(r: Result[shared FileHandle, IOError]) -> String {
    match r {
        Result.Ok(_) -> { return "ok" }
        Result.Err(e) -> { return describe(e) }
    }
}
IRON

build() {
    "${IRONC}" build "$@" >build.log 2>&1 || { cat build.log; echo "FAIL: build $*"; exit 1; }
}

# ── 1 and 2: the operations and their failures ──────────────────────────────
{ printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > ops.iron

func operations(path: String) -> Result[Void, IOError] {
    -- Write: creates, and empties what was there.
    IO.write_file(path, "old contents that must go").expect("the file is written")
    val w = try FileHandle.open(path, OpenMode.Write)
    println("write-new size {count(w.size())} position {count(w.position())}")
    try w.write("0123456789")
    try w.write("abcdefghij")
    println("written size {count(w.size())} position {count(w.position())}")
    try w.write_at(3, "XYZ")
    println("write_at keeps position {count(w.position())}")
    try w.write_at(25, "far")
    println("write_at past the end size {count(w.size())}")
    try w.sync()
    println("read on a write handle {show(w.read(4))}")
    println("read_at on a write handle {show(w.read_at(0, 4))}")
    println("read_into on a write handle {into(w, 4, 9)}")
    w.close()
    w.close()
    println("closed, fd as it was {w.fd >= 0}")
    println("write after close {done(w.write("x"))}")
    println("read after close {show(w.read(1))}")
    println("read_into after close {into(w, 4, 9)}")
    println("size after close {count(w.size())}")
    println("seek after close {done(w.seek(0))}")
    println("sync after close {done(w.sync())}")

    -- Read: the pieces, the end, the position.
    val r = try FileHandle.open(path, OpenMode.Read)
    println("size {count(r.size())}")
    println("first {show(r.read(5))} position {count(r.position())}")
    println("none {show(r.read(0))} position {count(r.position())}")
    println("read_at {show(r.read_at(8, 6))} position {count(r.position())}")
    println("next {show(r.read(5))}")
    -- read_into: only the part of the buffer it is given changes.
    try r.seek(1)
    println("read_into {into(r, 5, 9)} position {count(r.position())}")
    println("read_into nothing {into(r, 0, 3)} position {count(r.position())}")
    try r.seek(25)
    println("read_into the rest {into(r, 5, 9)}")
    println("read_into the end {into(r, 5, 9)}")
    try r.seek(18)
    val tail = try r.read(1000)
    println("tail {tail.byte_len()} {tail.byte_at(0)} {tail.byte_at(2)} {tail.byte_at(7)} {tail.byte_slice(7, 10)}")
    println("at the end {show(r.read(10))} {show(r.read(10))}")
    println("read_at the end {show(r.read_at(28, 10))} past {show(r.read_at(9000000000, 10))}")
    println("read_at far {show(r.read_at(9223372036854775807, 10))}")
    println("huge max {show(r.read_at(20, 9223372036854775807)).byte_len()}")
    try r.seek(1000)
    println("seek past the end {count(r.position())} {show(r.read(5))}")
    println("write on a read handle {done(r.write("x"))}")
    println("write_at on a read handle {done(r.write_at(0, "x"))}")
    println("truncate on a read handle {done(r.truncate(2))}")
    println("after the errors {show(r.read_at(0, 3))}")

    -- Append: every write goes to the end, wherever the position is.
    val a = try FileHandle.open(path, OpenMode.Append)
    try a.write("+one")
    try a.write("+two")
    println("appended size {count(a.size())}")
    println("read on an append handle {show(a.read(1))}")
    a.close()

    -- ReadWrite: keeps the contents; read, write and truncate together.
    val rw = try FileHandle.open(path, OpenMode.ReadWrite)
    println("kept {show(rw.read(3))}")
    try rw.write("--")
    println("in place {show(rw.read_at(0, 10))}")
    try rw.truncate(12)
    println("cut size {count(rw.size())} position {count(rw.position())}")
    try rw.truncate(16)
    val grown = try rw.read_at(10, 100)
    println("grown {grown.byte_len()} {grown.byte_at(1)} {grown.byte_at(2)} {grown.byte_at(5)}")
    try rw.seek(20)
    try rw.write("end")
    println("gap size {count(rw.size())} {show(rw.read_at(20, 9))}")
    -- bytes that are not text
    try rw.truncate(0)
    try rw.write_at(0, "a\0b" + String.from_byte(255) + "c")
    val raw = try rw.read_at(1, 3)
    println("binary {raw.byte_len()} {raw.byte_at(0)} {raw.byte_at(1)} {raw.byte_at(2)}")

    -- ReadWrite and Append create a file; Read does not.
    val made = try FileHandle.open("made-rw.txt", OpenMode.ReadWrite)
    println("created {count(made.size())}")
    val made2 = try FileHandle.open("made-append.txt", OpenMode.Append)
    println("created {count(made2.size())}")
    return Result.Ok()
}

-- `room` bytes of a buffer of `length` dots, from its second on, read from
-- `h`: the count, and the buffer after it.
func into(h: shared FileHandle, room: Int, length: Int) -> String {
    var buffer = fill(length, UInt8(46))
    match h.read_into(buffer.view_mut().slice(1, 1 + room)) {
        Result.Ok(n) -> { return "ok {n} [{buffer.view().to_string()}]" }
        Result.Err(e) -> { return "{describe(e)} [{buffer.view().to_string()}]" }
    }
}

-- A handle is lent to a function, which reads through it.
func first_bytes(h: shared FileHandle, n: Int) -> Result[String, IOError] {
    try h.seek(0)
    return h.read(n)
}

func main(args: [String]) {
    println("operations {done(operations("small.txt"))}")
    println("missing {opened(FileHandle.open("no-such-file.bin", OpenMode.Read))}")
    println("missing stays missing {IO.file_exists("no-such-file.bin")}")
    println("missing-dir {opened(FileHandle.open("no-dir/x.bin", OpenMode.Write))}")
    println("directory-read {opened(FileHandle.open(".", OpenMode.Read))}")
    println("directory-write {opened(FileHandle.open(".", OpenMode.Write))}")
    println("directory-append {opened(FileHandle.open(".", OpenMode.Append))}")
    println("directory-rw {opened(FileHandle.open(".", OpenMode.ReadWrite))}")
    println("empty-path {opened(FileHandle.open("", OpenMode.Read))}")
    println("zero-path {FileHandle.open("small.txt\0x", OpenMode.Read).is_err()}")
    println("under-file {opened(FileHandle.open("small.txt/x", OpenMode.Read))}")
    println("locked {opened(FileHandle.open("locked.bin", OpenMode.Read))}")
    match FileHandle.open("made-rw.txt", OpenMode.ReadWrite) {
        Result.Ok(h) -> {
            println("lent {done(h.write("lent to a function"))} {show(first_bytes(h, 4))}")
        }
        Result.Err(e) -> { println("lent {describe(e)}") }
    }
}
IRON

printf 'secret' > locked.bin
chmod 000 locked.bin
build ops.iron -o ops
./ops > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: ops stopped"; exit 1; }
cat > want.txt <<'WANT'
write-new size ok 0 position ok 0
written size ok 20 position ok 20
write_at keeps position ok 20
write_at past the end size ok 28
read on a write handle Other(small.txt, 9, Bad file descriptor)
read_at on a write handle Other(small.txt, 9, Bad file descriptor)
read_into on a write handle Other(small.txt, 9, Bad file descriptor) [.........]
closed, fd as it was true
write after close Closed(small.txt)
read after close Closed(small.txt)
read_into after close Closed(small.txt) [.........]
size after close Closed(small.txt)
seek after close Closed(small.txt)
sync after close Closed(small.txt)
size ok 28
first ok [012XY] position ok 5
none ok [] position ok 5
read_at ok [89abcd] position ok 5
next ok [Z6789]
read_into ok 5 [.12XYZ...] position ok 6
read_into nothing ok 0 [...] position ok 6
read_into the rest ok 3 [.far.....]
read_into the end ok 0 [.........]
tail 10 105 0 102 far
at the end ok [] ok []
read_at the end ok [] past ok []
read_at far ok []
huge max 13
seek past the end ok 1000 ok []
write on a read handle Other(small.txt, 9, Bad file descriptor)
write_at on a read handle Other(small.txt, 9, Bad file descriptor)
truncate on a read handle Other(small.txt, 9, Bad file descriptor)
after the errors ok [012]
appended size ok 36
read on an append handle Other(small.txt, 9, Bad file descriptor)
kept ok [012]
in place ok [012--Z6789]
cut size ok 12 position ok 5
grown 6 98 0 0
gap size ok 23 ok [end]
binary 3 0 98 255
created ok 0
created ok 0
operations ok
missing NotFound(no-such-file.bin)
missing stays missing false
missing-dir NotFound(no-dir/x.bin)
directory-read IsDirectory(.)
directory-write IsDirectory(.)
directory-append IsDirectory(.)
directory-rw IsDirectory(.)
empty-path InvalidPath()
zero-path true
under-file NotDirectory(small.txt/x)
WANT
# (root reads it anyway, and so does Windows, where chmod takes nothing away)
if cat locked.bin >/dev/null 2>&1; then
    printf 'locked ok\n' >> want.txt
else
    printf 'locked PermissionDenied(locked.bin)\n' >> want.txt
fi
printf 'lent ok ok [lent]\n' >> want.txt
diff -u --strip-trailing-cr want.txt out.txt || { echo "FAIL: ops"; exit 1; }

# ── 3: the caller's mistakes stop the program ───────────────────────────────
cat > stops.iron <<'IRON'
func run(what: String) -> Result[Void, IOError] {
    val h = try FileHandle.open("stops.bin", OpenMode.ReadWrite)
    val a = try FileHandle.open("stops-append.bin", OpenMode.Append)
    println("before")
    if what == "read" { val _ = h.read(-1) }
    if what == "read_at-offset" { val _ = h.read_at(-3, 4) }
    if what == "read_at-size" { val _ = h.read_at(0, -4) }
    if what == "write_at" { val _ = h.write_at(-5, "x") }
    if what == "seek" { val _ = h.seek(-6) }
    if what == "truncate" { val _ = h.truncate(-7) }
    if what == "append" { val _ = a.write_at(0, "x") }
    println("after")
    return Result.Ok()
}

func main(args: [String]) {
    val _ = run(args[0])
}
IRON
build stops.iron -o stops
[ "$(./stops none 2>&1 | tr -d '\r')" = "$(printf 'before\nafter')" ] || { echo "FAIL: stops none"; exit 1; }
expect_stop() {
    local kind="$1" want="$2" status=0
    ./stops "${kind}" > out.txt 2> err.txt || status=$?
    [ "${status}" -ne 0 ] || { echo "FAIL: ${kind} did not stop the program"; exit 1; }
    [ "$(tr -d '\r' < out.txt)" = "before" ] || { cat out.txt; echo "FAIL: ${kind}: output"; exit 1; }
    printf '%b' "${want}" > want.txt
    diff -u --strip-trailing-cr want.txt err.txt || { echo "FAIL: ${kind}: message"; exit 1; }
}
expect_stop read 'iron: FileHandle.read with a negative max_bytes\n  max_bytes: -1\n'
expect_stop read_at-offset 'iron: FileHandle.read_at with a negative offset\n  offset: -3\n'
expect_stop read_at-size 'iron: FileHandle.read_at with a negative max_bytes\n  max_bytes: -4\n'
expect_stop write_at 'iron: FileHandle.write_at with a negative offset\n  offset: -5\n'
expect_stop seek 'iron: FileHandle.seek with a negative offset\n  offset: -6\n'
expect_stop truncate 'iron: FileHandle.truncate with a negative size\n  size: -7\n'
expect_stop append 'iron: FileHandle.write_at on a file opened with OpenMode.Append\n'
IRON_PANIC_FORMAT=json ./stops seek 2> err.txt >/dev/null || true
printf '{"panic":"filehandle_negative","operation":"seek","argument":"offset","value":-6}\n' > want.txt
diff -u --strip-trailing-cr want.txt err.txt || { echo "FAIL: seek JSON message"; exit 1; }
IRON_PANIC_FORMAT=json ./stops append 2> err.txt >/dev/null || true
printf '{"panic":"filehandle_write_at_append"}\n' > want.txt
diff -u --strip-trailing-cr want.txt err.txt || { echo "FAIL: append JSON message"; exit 1; }

# ── 4: lines ────────────────────────────────────────────────────────────────
{ printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > lines.iron

-- The lines of `path` through a LineReader against IO.read_lines.
func compare(path: String) -> Result[String, IOError] {
    val want = try IO.read_lines(path)
    var lines = try LineReader.open(path)
    var n = 0
    var same = true
    var longest = 0
    while true {
        val line = try lines.next()
        if line == null { break }
        if n >= want.len() or want[n] != line { same = false }
        if line.byte_len() > longest { longest = line.byte_len() }
        n += 1
    }
    val again = try lines.next()
    return Result.Ok("{n} of {want.len()} same {same} longest {longest} after the end {again == null}")
}

func report(name: String, r: Result[String, IOError]) {
    match r {
        Result.Ok(text) -> { println("{name}: {text}") }
        Result.Err(e) -> { println("{name}: {describe(e)}") }
    }
}

func closed_early(path: String) -> Result[String, IOError] {
    var lines = try LineReader.open(path)
    val first = try lines.next()
    lines.close()
    lines.close()
    match lines.next() {
        Result.Ok(_) -> { return Result.Ok("a line after close()") }
        Result.Err(e) -> { return Result.Ok("first {first != null} then {describe(e)}") }
    }
    return Result.Ok("unreachable")
}

func line_or_end(line: String?) -> String {
    if line == null { return "the end" }
    return line
}

-- A reader given a handle the program opened and positioned: it reads
-- from the position on, and the program's reference stays usable.
func given(path: String) -> Result[String, IOError] {
    val h = try FileHandle.open(path, OpenMode.Read)
    try h.seek(6)
    var lines = LineReader.new(h)
    val first = try lines.next()
    -- read_at does not move the position the reader relies on
    val head = try h.read_at(0, 4)
    val second = try lines.next()
    val third = try lines.next()
    val size = try h.size()
    return Result.Ok("[{line_or_end(first)}] [{line_or_end(second)}] [{line_or_end(third)}] head {head} size {size}")
}

-- The program closes the handle under the reader: the lines the reader
-- already holds come, then the read that is needed fails with Closed.
func closed_under(path: String) -> Result[String, IOError] {
    val h = try FileHandle.open(path, OpenMode.Read)
    var lines = LineReader.new(h)
    val first = try lines.next()
    h.close()
    var held = 0
    while true {
        match lines.next() {
            Result.Ok(line) -> {
                if line == null { return Result.Ok("the end without an error") }
                held += 1
            }
            Result.Err(e) -> { return Result.Ok("first {first != null} held {held} then {describe(e)}") }
        }
    }
    return Result.Ok("unreachable")
}

-- The reader ends before the program's reference: the file stays open.
func reader_ends_first(path: String) -> Result[String, IOError] {
    val h = try FileHandle.open(path, OpenMode.Read)
    {
        var lines = LineReader.new(h)
        val first = try lines.next()
    }
    val size = try h.size()
    -- two readers of one file share its position: the second goes on
    -- where the first one's piece ended, which here is the end
    var again = LineReader.new(h)
    val rest = try again.next()
    return Result.Ok("open after the reader {size > 0} second reader at the end {rest == null}")
}

-- A program's own wrapper keeps a handle the same way.
object Tail {
    val file: shared FileHandle
    var seen: Int
    init(file: shared FileHandle) {
        self.file = file
        self.seen = 0
    }
    func more() -> Result[String, IOError] {
        val piece = try self.file.read_at(self.seen, 1000)
        self.seen += piece.byte_len()
        return Result.Ok(piece)
    }
}

func wrapper(path: String) -> Result[String, IOError] {
    val h = try FileHandle.open(path, OpenMode.ReadWrite)
    try h.truncate(0)
    var tail = Tail(h)
    try h.write("one")
    val a = try tail.more()
    try h.write("two")
    val b = try tail.more()
    val c = try tail.more()
    return Result.Ok("{a} {b} [{c}]")
}

func main(args: [String]) {
    var body = StringBuilder.new()
    for i in range(500) {
        body.push_str("line {i} ")
        body.push_str("x".repeat(i % 23))
        if i % 7 == 0 { body.push_str("\r") }
        body.push_str("\n")
        if i % 50 == 0 { body.push_str("\n") }
    }
    body.push_str("the last line has no newline")
    IO.write_file("lines.txt", body.finish()).expect("the text file is written")
    report("mixed", compare("lines.txt"))

    -- Lines longer than a piece (65536 bytes), and one exactly a piece.
    var long = StringBuilder.new()
    long.push_str("y".repeat(65535))
    long.push_str("\n")
    long.push_str("z".repeat(300000))
    long.push_str("\r\nshort\n")
    long.push_str("w".repeat(65536))
    long.push_str("\n")
    IO.write_file("long.txt", long.finish()).expect("the long file is written")
    report("long", compare("long.txt"))

    IO.write_file("empty.txt", "").expect("the empty file is written")
    report("empty", compare("empty.txt"))
    IO.write_file("one.txt", "only\n").expect("written")
    report("one", compare("one.txt"))
    IO.write_file("blank.txt", "\n\n\r\n").expect("written")
    report("blank", compare("blank.txt"))
    IO.write_file("cr.txt", "a\rb\r\nc\r").expect("written")
    report("carriage returns", compare("cr.txt"))
    report("missing", compare("no-such-file.txt"))
    match LineReader.open("no-such-file.txt") {
        Result.Ok(_) -> { println("missing reader: opened") }
        Result.Err(e) -> { println("missing reader: {describe(e)}") }
    }
    match LineReader.open(".") {
        Result.Ok(_) -> { println("directory reader: opened") }
        Result.Err(e) -> { println("directory reader: {describe(e)}") }
    }
    report("closed early", closed_early("lines.txt"))
    IO.write_file("given.txt", "skip\n\nalpha\nbeta").expect("written")
    report("given", given("given.txt"))
    report("closed under", closed_under("lines.txt"))
    report("reader ends first", reader_ends_first("one.txt"))
    report("wrapper", wrapper("wrapper.txt"))
}
IRON
build lines.iron -o lines
./lines > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: lines stopped"; exit 1; }
cat > want.txt <<'WANT'
mixed: 511 of 511 same true longest 31 after the end true
long: 4 of 4 same true longest 300000 after the end true
empty: 0 of 0 same true longest 0 after the end true
one: 1 of 1 same true longest 4 after the end true
blank: 3 of 3 same true longest 0 after the end true
carriage returns: 2 of 2 same true longest 3 after the end true
missing: NotFound(no-such-file.txt)
missing reader: NotFound(no-such-file.txt)
directory reader: IsDirectory(.)
closed early: first true then Closed(lines.txt)
given: [alpha] [beta] [the end] head skip size 16
closed under: first true held 509 then Closed(lines.txt)
reader ends first: open after the reader true second reader at the end true
wrapper: one two []
WANT
diff -u --strip-trailing-cr want.txt out.txt || { echo "FAIL: lines"; exit 1; }

# ── 5: a handle is held by several owners, and each file is closed once ─────
{ printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > moves.iron

-- The descriptors this process has open (Linux), or -1.
func open_descriptors() -> Int {
    match IO.list_files("/proc/self/fd") {
        Result.Ok(names) -> { return names.len() }
        Result.Err(_) -> { return -1 }
    }
}

-- A function returns the handle it opened and wrote through.
func start(path: String) -> Result[shared FileHandle, IOError] {
    val h = try FileHandle.open(path, OpenMode.Write)
    try h.write("header\n")
    return Result.Ok(h)
}

-- An object of the program keeps a handle and writes through it.
object Journal {
    val file: shared FileHandle
    var entries: Int
    init(file: shared FileHandle) {
        self.file = file
        self.entries = 0
    }
    func add(text: String) -> Result[Void, IOError] {
        try self.file.write(text + "\n")
        self.entries += 1
        return Result.Ok()
    }
}

func journal(path: String) -> Result[Journal, IOError] {
    val h = try start(path)
    var j = Journal(h)
    try j.add("first")
    return Result.Ok(j)
}

func work(path: String) -> Result[Int, IOError] {
    var j = try journal(path)
    try j.add("second")
    try j.add("third")
    -- a second reference on one path only: the file is closed once either way
    val spare = try start(path + ".spare")
    if j.entries > 100 {
        val kept = spare
        try kept.write("never")
    }
    var handles: [shared FileHandle] = []
    val listed = try start(path + ".listed")
    handles.push(listed)
    handles.push(listed)
    val one = try start(path + ".shared")
    val both = one
    try both.write("through another reference\n")
    -- closed by hand through one reference: closed for all of them, and
    -- the references that end later close nothing
    val early = try start(path + ".early")
    val other = early
    other.close()
    match early.write("late") {
        Result.Ok(_) -> { println("a write after close() through another reference") }
        Result.Err(e) -> {
            match e {
                IOError.Closed(_) -> {}
                else -> { println("after close: {describe(e)}") }
            }
        }
    }
    return Result.Ok(j.entries)
}

-- Handles that were closed by hand and are still held name their file in
-- the error, also once their descriptor numbers have other files (the
-- path used to be "" from then on).
func stale(path: String) -> Result[Int, IOError] {
    var kept: [shared FileHandle] = []
    for i in range(40) {
        val h = try FileHandle.open("{path}.{i % 5}", OpenMode.ReadWrite)
        h.close()
        kept.push(h)
    }
    val open_now = try FileHandle.open(path + ".now", OpenMode.ReadWrite)
    var named = 0
    for i in range(40) {
        if describe_result(kept[i].size()) == "Closed({path}.{i % 5})" { named += 1 }
    }
    try open_now.write("the file that has the number now is not touched")
    return Result.Ok(named)
}

func describe_result(r: Result[Int, IOError]) -> String {
    match r {
        Result.Ok(n) -> { return "ok {n}" }
        Result.Err(e) -> { return describe(e) }
    }
}

-- Two tasks read one file through one handle with read_at, which has no
-- position to share; then one task closes the file while the other still
-- reads: each read gives its bytes or IOError.Closed, never anything else.
func tasks(path: String) -> Result[String, IOError] {
    try IO.write_file(path, "0123456789".repeat(1000))
    val h = try FileHandle.open(path, OpenMode.Read)
    val reader = spawn("reader") {
        var good = 0
        for i in range(2000) {
            match h.read_at((i % 1000) * 10, 10) {
                Result.Ok(piece) -> { if piece == "0123456789" { good += 1 } }
                Result.Err(_) -> {}
            }
        }
        return good
    }
    var good = 0
    for i in range(2000) {
        match h.read_at((i % 1000) * 10, 10) {
            Result.Ok(piece) -> { if piece == "0123456789" { good += 1 } }
            Result.Err(_) -> {}
        }
    }
    val theirs = await reader

    -- read_at in one task leaves the position alone that read in another
    -- relies on (Windows has no read at an offset: the runtime moves the
    -- position and puts it back, under a lock)
    val seq = try FileHandle.open(path, OpenMode.Read)
    val prober = spawn("prober") {
        var hits = 0
        for i in range(3000) {
            match seq.read_at(5 + (i % 900) * 10, 10) {
                Result.Ok(piece) -> { if piece == "5678901234" { hits += 1 } }
                Result.Err(_) -> {}
            }
        }
        return hits
    }
    var in_step = 0
    for i in range(1000) {
        match seq.read(10) {
            Result.Ok(piece) -> { if piece == "0123456789" { in_step += 1 } }
            Result.Err(_) -> {}
        }
    }
    val hits = await prober
    if in_step != 1000 or hits != 3000 {
        return Result.Ok("read {in_step} of 1000 in step, read_at {hits} of 3000")
    }

    val closer = spawn("closer") {
        h.close()
    }
    var wrong = 0
    for i in range(2000) {
        match h.read_at(0, 10) {
            Result.Ok(piece) -> { if piece != "0123456789" { wrong += 1 } }
            Result.Err(e) -> {
                match e {
                    IOError.Closed(_) -> {}
                    else -> { wrong += 1 }
                }
            }
        }
    }
    await closer
    return Result.Ok("{good} {theirs} wrong {wrong} closed {h.read_at(0, 1).is_err()}")
}

func main(args: [String]) {
    val before = open_descriptors()
    for round in range(50) {
        match work("journal.txt") {
            Result.Ok(n) -> {
                if round == 0 { println("entries {n}") }
            }
            Result.Err(e) -> { println("work {describe(e)}") }
        }
        match stale("stale.txt") {
            Result.Ok(named) -> {
                if round == 0 { println("closed handles that name their file {named}") }
            }
            Result.Err(e) -> { println("stale {describe(e)}") }
        }
        match tasks("tasks.txt") {
            Result.Ok(text) -> {
                if round == 0 { println("tasks {text}") }
                if text != "2000 2000 wrong 0 closed true" { println("tasks round {round}: {text}") }
            }
            Result.Err(e) -> { println("tasks {describe(e)}") }
        }
    }
    println("descriptors left open {open_descriptors() - before}")
    println("journal {show(IO.read_file("journal.txt"))}")
    println("shared {show(IO.read_file("journal.txt.shared"))}")
}
IRON
build moves.iron -o moves
./moves > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: moves stopped"; exit 1; }
cat > want.txt <<'WANT'
entries 3
closed handles that name their file 40
tasks 2000 2000 wrong 0 closed true
descriptors left open 0
journal ok [header
first
second
third
]
shared ok [header
through another reference
]
WANT
if [ ! -d /proc/self/fd ]; then
    grep -v '^descriptors left open' out.txt > out.trimmed && mv out.trimmed out.txt
    grep -v '^descriptors left open' want.txt > want.trimmed && mv want.trimmed want.txt
fi
diff -u --strip-trailing-cr want.txt out.txt || { echo "FAIL: moves"; exit 1; }
if command -v valgrind >/dev/null 2>&1; then
    for program in ops moves lines; do
        valgrind -q --error-exitcode=9 --leak-check=full "./${program}" > /dev/null 2> valgrind.log ||
            { cat valgrind.log; echo "FAIL: ${program} under valgrind"; exit 1; }
    done
fi
for mode in on strict; do
    for program in ops lines moves stops; do
        "${IRONC}" check --borrow-check="${mode}" "${program}.iron" >check.log 2>&1 ||
            { cat check.log; echo "FAIL: ${program}.iron is rejected with --borrow-check=${mode}"; exit 1; }
    done
done

if [ "$(uname -s)" = "Linux" ] && [ -r /proc/self/status ]; then
    # ── 6: files that are not files ─────────────────────────────────────────
    { printf 'import io\n\n'; cat describe.txt; cat <<'IRON'; } > special.iron

func proc() -> Result[Void, IOError] {
    -- /proc/version reports size 0 and does not change while the system runs.
    val whole = IO.read_file("/proc/version").expect("/proc/version is readable")
    val h = try FileHandle.open("/proc/version", OpenMode.Read)
    println("proc size {count(h.size())}")
    var joined = ""
    while true {
        val piece = try h.read(5)
        if piece.byte_len() == 0 { break }
        joined += piece
    }
    println("proc {whole.byte_len() > 10} {joined == whole}")
    try h.seek(0)
    println("proc-all {(try h.read(1048576)) == whole}")
    var lines = try LineReader.open("/proc/version")
    val first = try lines.next()
    println("proc-line {first != null}")
    return Result.Ok()
}

-- /proc/self/environ reports size 0 and holds more than 20000 bytes here
-- (the script sets IRON_FH_PAD): a read that asks for more than the first
-- guess of the piece goes on in a wider String until the file ends or the
-- piece is full.
func grown() -> Result[Void, IOError] {
    val h = try FileHandle.open("/proc/self/environ", OpenMode.Read)
    println("grown size {count(h.size())}")
    val all = try h.read(1048576)
    println("grown whole {all.byte_len() >= 20000} {all.contains("IRON_FH_PAD=xxxxxxxx")}")
    println("grown end {(try h.read(1048576)).byte_len()}")
    val again = try h.read_at(0, 1048576)
    println("grown read_at {again.byte_len() == all.byte_len()}")
    println("grown full piece {(try h.read_at(5, 9000)).byte_len()}")
    println("grown past the guess by one {(try h.read_at(5, 4097)).byte_len()}")
    try h.seek(0)
    var total = 0
    while true {
        val piece = try h.read(5000)
        if piece.byte_len() == 0 { break }
        total += piece.byte_len()
    }
    println("grown pieces {total == all.byte_len()}")
    return Result.Ok()
}

-- `path`: a pipe with "abcdef" waiting in it.
func pipe(path: String) -> Result[Void, IOError] {
    val h = try FileHandle.open(path, OpenMode.ReadWrite)
    println("pipe {show(h.read(4))}")
    var buffer = fill(100, UInt8(0))
    println("pipe what is there {count(h.read_into(buffer.view_mut()))} {buffer[0]} {buffer[1]} {buffer[2]}")
    println("pipe position {count(h.position())}")
    println("pipe seek {done(h.seek(1))}")
    println("pipe read_at {show(h.read_at(0, 2))}")
    println("pipe write {done(h.write("gh"))} {show(h.read(100))}")
    return Result.Ok()
}

func full() -> Result[Void, IOError] {
    val h = try FileHandle.open("/dev/full", OpenMode.Write)
    println("full {done(h.write("does not fit"))}")
    println("full write_at {done(h.write_at(4, "x"))}")
    println("full empty write {done(h.write(""))}")
    return Result.Ok()
}

func main(args: [String]) {
    println("proc {done(proc())}")
    println("grown {done(grown())}")
    println("pipe {done(pipe(args[0]))}")
    println("full {done(full())}")
}
IRON
    build special.iron -o special
    mkfifo pipe
    # The script holds the pipe open for reading and writing, so that no
    # open and no close in the program waits for another process.
    exec 3<>pipe
    printf 'abcdef' >&3
    status=0
    IRON_FH_PAD="$(head -c 20000 /dev/zero | tr '\0' 'x')" \
        timeout 60 ./special pipe > out.txt 2> err.txt || status=$?
    exec 3>&-
    [ "${status}" -eq 0 ] || { cat out.txt err.txt; echo "FAIL: special stopped (${status})"; exit 1; }
    cat > want.txt <<'WANT'
proc size ok 0
proc true true
proc-all true
proc-line true
proc ok
grown size ok 0
grown whole true true
grown end 0
grown read_at true
grown full piece 9000
grown past the guess by one 4097
grown pieces true
grown ok
pipe ok [abcd]
pipe what is there ok 2 101 102 0
pipe position Other(pipe, 29, Illegal seek)
pipe seek Other(pipe, 29, Illegal seek)
pipe read_at Other(pipe, 29, Illegal seek)
pipe write ok ok [gh]
pipe ok
WANT
    if [ -w /dev/full ]; then
        cat >> want.txt <<'WANT'
full DiskFull(/dev/full, 0)
full write_at DiskFull(/dev/full, 0)
full empty write ok
full ok
WANT
    else
        grep -v '^full' out.txt > kept.txt || true
        mv kept.txt out.txt
    fi
    diff -u --strip-trailing-cr want.txt out.txt || { echo "FAIL: special"; exit 1; }

    # ── 7: a file larger than a String and than memory ──────────────────────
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

func walk(path: String) -> Result[Void, IOError] {
    val h = try FileHandle.open(path, OpenMode.ReadWrite)
    println("size {count(h.size())}")
    var marks = ""
    var pieces = 0
    var offset = 0
    while true {
        val piece = try h.read(67108864)
        if piece.byte_len() == 0 { break }
        marks += marks_of(piece, offset)
        offset += piece.byte_len()
        pieces += 1
    }
    println("bytes {offset} pieces {pieces} position {count(h.position())}")
    println("marks {marks.trim()}")
    println("flat {peak_kib() < 262144}")
    -- past 4 GiB: seek and read, read_at, write_at and read back
    try h.seek(4294967301)
    println("seek {show(h.read(1))} position {count(h.position())}")
    val last = try h.read_at(6442450928, 100)
    println("last {last.byte_len()} {last.byte_at(15)}")
    try h.write_at(5368709120, "D")
    println("write_at {show(h.read_at(5368709120, 1))} size {count(h.size())}")
    return Result.Ok()
}

func main(args: [String]) {
    match walk(args[0]) {
        Result.Ok(_) -> {}
        Result.Err(e) -> { println("walk {describe(e)}") }
    }
}
IRON
    build --release walk.iron -o walk
    # Sparse: no disk space is used and reading it yields zero bytes.
    truncate -s 6442450944 huge.bin
    printf 'A' | dd of=huge.bin bs=1 seek=0 conv=notrunc status=none
    printf 'B' | dd of=huge.bin bs=1 seek=4294967301 conv=notrunc status=none
    printf 'C' | dd of=huge.bin bs=1 seek=6442450943 conv=notrunc status=none
    ./walk huge.bin > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: walk stopped"; exit 1; }
    cat > want.txt <<'WANT'
size ok 6442450944
bytes 6442450944 pieces 96 position ok 6442450944
marks 0:65 4294967301:66 6442450943:67
flat true
seek ok [B] position ok 4294967302
last 16 67
write_at ok [D] size ok 6442450944
WANT
    diff -u --strip-trailing-cr want.txt out.txt || { echo "FAIL: walk"; exit 1; }
fi
echo "filehandle_ops OK"
