#!/usr/bin/env bash
# filehandle_moves.sh: an open file is held through the `shared
# FileHandle` that FileHandle.open gives (#2209), and goes where any
# handle goes.
#
# A reference is given on on some paths only, in a loop, out of an
# optional local, into a Result, an object, an enum payload, a tuple, a
# list and a map. Every file is closed exactly once, when its last
# reference ends: no descriptor is left open (Linux), and no error or leak
# under valgrind when it is installed. The program is accepted in the
# three borrow modes.
#
# (Until FileHandle.open gave a shared handle this test moved a plain
# FileHandle with take(), #2299; a program has no plain FileHandle now.)
#
# Usage: filehandle_moves.sh IRONC_BIN
set -euo pipefail

IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d -t iron-fh-moves-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"

cat > shapes.iron <<'IRON'
import io

-- A handle given on on some paths only, in a loop and assigned again,
-- out of an optional local, and into an object field, an enum payload, a
-- tuple, a list and a map: every file is closed once, when the last
-- reference to it ends.
func fds() -> Int {
    match IO.list_files("/proc/self/fd") {
        Result.Ok(names) -> { return names.len() }
        Result.Err(_) -> { return -1 }
    }
}

enum Slot { Empty, Full(shared FileHandle) }

object Pair {
    val a: shared FileHandle
    val n: Int
}

object Deep {
    var inner: Pair?
    init() { self.inner = null }
}

func open(p: String) -> Result[shared FileHandle, IOError] {
    return FileHandle.open(p, OpenMode.ReadWrite)
}

func branches(p: String, k: Int) -> Result[Int, IOError] {
    val h = try open(p)
    var out = 0
    if k == 1 {
        val g = h
        out = g.fd
    } elif k == 2 {
        var xs: [shared FileHandle] = []
        xs.push(h)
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
        val g = h
        if g.fd < 0 { total -= 100 }
        total += 1
        h = try open(p + "{i}")
    }
    return Result.Ok(total)
}

func optional_local(p: String) -> Result[Bool, IOError] {
    var o: shared FileHandle? = try open(p)
    var kept: shared FileHandle? = null
    if o != null {
        kept = o
        o = null
    }
    return Result.Ok(kept != null)
}

func holders(p: String) -> Result[Int, IOError] {
    val a = try open(p + "a")
    val pair = Pair(a, 4)
    var d = Deep()
    d.inner = pair
    val b = try open(p + "b")
    val s = Slot.Full(b)
    val c = try open(p + "c")
    val t = (c, 7)
    var m: Map[Int, shared FileHandle] = Map()
    val e = try open(p + "e")
    m.put(1, e)
    var n = 0
    match s {
        Slot.Full(h) -> { n = 1 }
        Slot.Empty -> {}
    }
    return Result.Ok(n + m.len())
}

func early(p: String, stop: Bool) -> Result[shared FileHandle, IOError] {
    val h = try open(p)
    if stop {
        return Result.Err(IOError.NotFound("early"))
    }
    defer println("deferred")
    return Result.Ok(h)
}

-- A handle inside other field types: a list of handles in a field and in
-- an enum payload, a generic object, an object held by value in another,
-- and a handle read back out of an optional field.
object Keeper {
    var file: shared FileHandle?
    init() { self.file = null }
}

object Wrap[T] {
    val inner: T
    val n: Int
}

object Many {
    var all: [shared FileHandle]
    init() { self.all = [] }
}

object Outer {
    val pair: Pair
    val name: String
}

enum Carry { Nothing, Some([shared FileHandle]), Table(Map[String, [shared FileHandle]]) }

func from_field(p: String) -> Result[Int, IOError] {
    var k = Keeper()
    val h = try open(p)
    k.file = h
    val out = k.file
    k.file = null
    var n = 0
    if out != null { n = 1 }
    if k.file == null { n += 10 }
    return Result.Ok(n)
}

func inside(p: String) -> Result[Int, IOError] {
    val a = try open(p + "a")
    val w = Wrap[shared FileHandle](a, 3)
    var m = Many()
    for i in range(3) {
        val h = try open(p + "{i}")
        m.all.push(h)
    }
    val last = m.all.pop()
    val b = try open(p + "b")
    val o = Outer(Pair(b, 2), "x")
    var l: [shared FileHandle] = []
    val c = try open(p + "c")
    l.push(c)
    val carried = Carry.Some(l.take())
    var t: Map[String, [shared FileHandle]] = Map()
    var l2: [shared FileHandle] = []
    val d = try open(p + "d")
    l2.push(d)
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
