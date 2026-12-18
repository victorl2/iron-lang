#!/usr/bin/env bash
# filehandle_moves.sh: a FileHandle moves with take() as any nocopy object
# does, and an object may hold one in a plain field (#2209, #2299).
#
#   1. take() of a FileHandle local was E0338 ("a resource of the runtime
#      stays where it was made"): the handle was listed with the types that
#      are reference counted behind their value, which it is not.
#   2. An object with a field of type FileHandle or [FileHandle], and an
#      enum with a [FileHandle] in a payload, were accepted and their C did
#      not compile: Iron_FileHandle and its list were declared after the
#      struct that holds one.
#
# A handle is moved on some paths only, in a loop, out of an optional
# local, into a Result, an object, an enum payload, a tuple, a list and a
# map. Every file is closed exactly once: no descriptor is left open
# (Linux), and no error or leak under valgrind when it is installed. The
# program is accepted in the three borrow modes.
#
# Usage: filehandle_moves.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d -t iron-fh-moves-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

cat > shapes.iron <<'IRON'
import io

-- A handle moved on some paths only, moved in a loop and assigned again,
-- moved out of an optional local, and moved into an object with a plain
-- FileHandle field, an enum payload, a tuple, a list and a map: every
-- file is closed once.
func fds() -> Int {
    match IO.list_files("/proc/self/fd") {
        Result.Ok(names) -> { return names.len() }
        Result.Err(_) -> { return -1 }
    }
}

enum Slot { Empty, Full(FileHandle) }

object Pair {
    val a: FileHandle
    val n: Int
}

object Deep {
    var inner: Pair?
    init() { self.inner = null }
}

func open(p: String) -> Result[FileHandle, IOError] {
    return FileHandle.open(p)
}

func branches(p: String, k: Int) -> Result[Int, IOError] {
    val h = try open(p)
    var out = 0
    if k == 1 {
        val g = h.take()
        out = g.fd
    } elif k == 2 {
        var xs: [FileHandle] = []
        xs.push(h.take())
        out = xs[0].fd
        val back = xs.pop()
        out = 2
    } else {
        out = h.fd
    }
    return Result.Ok(out)
}

func reassign(p: String) -> Result[Int, IOError] {
    var h = try open(p)
    var total = 0
    for i in range(3) {
        val g = h.take()
        if g.fd < 0 { total -= 100 }
        total += 1
        h = try open(p + "{i}")
    }
    return Result.Ok(total)
}

func optional_local(p: String) -> Result[Bool, IOError] {
    var o: FileHandle? = try open(p)
    var kept: FileHandle? = null
    if o != null {
        kept = o.take()
    }
    return Result.Ok(kept != null)
}

func holders(p: String) -> Result[Int, IOError] {
    val a = try open(p + "a")
    val pair = Pair(a.take(), 4)
    var d = Deep()
    d.inner = pair.take()
    val b = try open(p + "b")
    val s = Slot.Full(b.take())
    val c = try open(p + "c")
    val t = (c.take(), 7)
    var m: Map[Int, FileHandle] = Map()
    val e = try open(p + "e")
    m.put(1, e.take())
    var n = 0
    match s {
        Slot.Full(h) -> { n = 1 }
        Slot.Empty -> {}
    }
    return Result.Ok(n + m.len())
}

func early(p: String, stop: Bool) -> Result[FileHandle, IOError] {
    val h = try open(p)
    if stop {
        return Result.Err(IOError.NotFound("early"))
    }
    defer println("deferred")
    return Result.Ok(h.take())
}

-- A handle inside other field types: a list of handles in a field and in
-- an enum payload (their C did not compile either), a generic object, an
-- object held by value in another, and a handle taken back out of an
-- optional field.
object Keeper {
    var file: FileHandle?
    init() { self.file = null }
}

object Wrap[T] {
    val inner: T
    val n: Int
}

object Many {
    var all: [FileHandle]
    init() { self.all = [] }
}

object Outer {
    val pair: Pair
    val name: String
}

enum Carry { Nothing, Some([FileHandle]), Table(Map[String, [FileHandle]]) }

func from_field(p: String) -> Result[Int, IOError] {
    var k = Keeper()
    val h = try open(p)
    k.file = h.take()
    val out = k.file.take()
    var n = 0
    if out != null { n = 1 }
    if k.file == null { n += 10 }
    return Result.Ok(n)
}

func inside(p: String) -> Result[Int, IOError] {
    val a = try open(p + "a")
    val w = Wrap[FileHandle](a.take(), 3)
    var m = Many()
    for i in range(3) {
        val h = try open(p + "{i}")
        m.all.push(h.take())
    }
    val last = m.all.pop()
    val b = try open(p + "b")
    val o = Outer(Pair(b.take(), 2), "x")
    var l: [FileHandle] = []
    val c = try open(p + "c")
    l.push(c.take())
    val carried = Carry.Some(l.take())
    var t: Map[String, [FileHandle]] = Map()
    var l2: [FileHandle] = []
    val d = try open(p + "d")
    l2.push(d.take())
    t.put("d", l2.take())
    val table = Carry.Table(t.take())
    var n = w.n + m.all.len() + o.pair.n
    match carried {
        Carry.Some(hs) -> { n += hs.len() }
        else -> {}
    }
    return Result.Ok(n)
}

func main() {
    val before = fds()
    for round in range(20) {
        for k in range(4) {
            val _ = branches("shape_{k}", k)
        }
        val _ = reassign("shape_r")
        val _ = optional_local("shape_o")
        val _ = holders("shape_h")
        val x = early("shape_e", round % 2 == 0)
        val f = from_field("shape_f")
        val i = inside("shape_i")
        if round == 0 { println("field {f.value_or(-1)} inside {i.value_or(-1)}") }
    }
    println("left open {fds() - before}")
}
IRON
"${IRONC}" build shapes.iron -o shapes >build.log 2>&1 || { cat build.log; echo "FAIL: build shapes.iron"; exit 1; }
./shapes > out.txt 2> err.txt || { cat out.txt err.txt; echo "FAIL: shapes stopped"; exit 1; }
grep -qx "field 11 inside 8" out.txt || { cat out.txt; echo "FAIL: values"; exit 1; }
[ "$(grep -c '^deferred$' out.txt)" = "10" ] || { cat out.txt; echo "FAIL: deferred blocks"; exit 1; }
if [ -d /proc/self/fd ]; then
    [ "$(tail -1 out.txt)" = "left open 0" ] || { cat out.txt; echo "FAIL: descriptors left open"; exit 1; }
fi
if command -v valgrind >/dev/null 2>&1; then
    valgrind -q --error-exitcode=9 --leak-check=full ./shapes > /dev/null 2> valgrind.log ||
        { cat valgrind.log; echo "FAIL: shapes under valgrind"; exit 1; }
fi
for mode in on strict; do
    "${IRONC}" check --borrow-check="${mode}" shapes.iron >check.log 2>&1 ||
        { cat check.log; echo "FAIL: shapes.iron is rejected with --borrow-check=${mode}"; exit 1; }
done

# What does not move is still refused: a Mutex stays where it was made.
cat > lock.iron <<'IRON'
func main() {
    val m = Mutex(1)
    val n = m.take()
}
IRON
if "${IRONC}" check lock.iron >check.log 2>&1; then
    echo "FAIL: take() of a Mutex is accepted"; exit 1
fi
grep -q "E0338" check.log || { cat check.log; echo "FAIL: take() of a Mutex is not E0338"; exit 1; }

echo "filehandle_moves OK"
