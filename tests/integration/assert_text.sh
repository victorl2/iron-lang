#!/usr/bin/env bash
# The String of `assert(condition, "text")` is made only where the assertion
# fails (#3520). The program stops as before: what it printed first, the
# message with every byte of the text, SIGABRT; in every build mode. A text
# that something else reads too is made as any other.
# Usage: assert_text.sh IRONC_BIN
set -u
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
ulimit -c 0
cd "$WORK" || exit 2
stop() { echo "assert_text FAILED: $1"; exit 1; }
cat > texts.iron <<'X'
func at(xs: [Int], i: Int) -> Int {
    assert(i >= 0, "an index is never negative: \"%d\" \\ 100% of the time, \tcafé")
    assert(i < 100, "short")
    return xs[i % xs.len()]
}

func side(var n: Int) -> Bool {
    n += 1
    return n < 3
}

func both(ok: Bool) -> String {
    val text = "a text that is read here and by the assertion"
    assert(ok, text)
    return text
}

func message(n: Int) -> String {
    println("message {n}")
    return "computed {n}"
}

func failed() -> Result[String, String] { return Result.Err("from message") }

func checked(ok: Bool) -> Result[String, String] {
    assert(ok, try failed())
    return Result.Ok("passed")
}

func main(args: [String]) {
    var n = 0
    assert(side(n), "a condition is computed once, whatever it does")
    assert(side(n), "a condition is computed once, whatever it does")
    assert(n == 2, "interpolated {message(n)}")
    assert(n == 2, message(n))
    defer assert(n == 2, message(n))
    assert(checked(true).expect("not evaluated") == "passed")
    assert(checked(false).is_err())
    println("n {n}, {at([4, 5, 6], 1)}, {both(true)}")
    if args[0] == "computed" { assert(side(n), "failed: {message(n)}") }
    if args[0] == "negative" { println("{at([1], -1)}") }
    if args[0] == "large" { println("{at([1], 100)}") }
    if args[0] == "shared" { println(both(false)) }
    if args[0] == "side" { assert(side(n), "a condition is computed once, whatever it does") }
    println("end")
}
X
first="n 2, 5, a text that is read here and by the assertion"
for mode in "" --release --no-optimize --debug; do
    "$IRONC" build $mode texts.iron -o texts > log 2>&1 || { cat log; stop "does not build ($mode)"; }
    [ "$(./texts none)" = "$first
end" ] || stop "a program whose assertions hold ($mode): $(./texts none 2>&1)"
    for way in negative large shared side computed; do
        before="$first"
        case $way in
            negative) text=$'an index is never negative: "%d" \\ 100% of the time, \tcafé' ;;
            large) text="short" ;;
            computed) text="failed: computed 3"; before="$first
message 3" ;;
            shared) text="a text that is read here and by the assertion" ;;
            side) text="a condition is computed once, whatever it does" ;;
        esac
        out="$(./texts $way 2> err)"
        rc=$?
        [ $rc -ge 128 ] || stop "$way goes on ($mode): exit $rc"
        [ "$out" = "$before" ] || stop "$way printed ($mode): $out"
        grep -qxF "assertion failed: $text" err || { cat err; stop "$way has another message ($mode)"; }
    done
done
"$IRONC" build --release --emit-c texts.iron > log 2>&1 || { cat log; stop "no C"; }
body() { awk -v name="$1" '$0 ~ "(^|[ *])Iron_" name "\\(" && /\{$/ { on = 1 } on { print } on && /^}/ { exit }' .iron-build/texts.c; }
[ -n "$(body at)" ] || stop "at() is not in the C"
[ "$(body at | grep -c 'iron_assert_text(')" = 2 ] || { body at; stop "at() does not test where the assertion stands"; }
body at | grep -q "Iron_String" && { body at; stop "at() makes a String"; }
echo "assert_text OK"
