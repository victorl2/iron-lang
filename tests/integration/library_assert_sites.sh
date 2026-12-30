#!/usr/bin/env bash
# The library body, the optimized move out of an owned Result and the
# specialization for Void must all give the line of the call (#2459).
set -eu
compiler="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
ulimit -c 0
cd "$work"
cat > sites.iron <<'IRON'
func number() -> Result[Int, String] { return Result.Err("no") }
func words() -> Result[[String], String] { return Result.Err("no") }
func run() -> Result[Void, String] { return Result.Err("no") }

func probe(name: String) {
    if name == "number" {
        val n = number().expect("missing " + name)
        println("{n}")
    }
    if name == "words" {
        val xs = words().expect("missing words")
        println("{xs.len()}")
    }
    if name == "run" {
        run().expect("missing run")
    }
    if name == "literal" { assert(false, "missing literal") }
    if name == "message" { assert(false, "missing " + name) }
}
func main(args: [String]) { probe(args[0]) }
IRON
for mode in --dev --release --no-optimize; do
    "$compiler" build "$mode" sites.iron -o sites
    ./sites none
    for case_name in number words run literal message; do
        line=$(grep -nF "if name == \"$case_name\"" sites.iron | cut -d: -f1)
        case $case_name in number|words|run) line=$((line + 1));; esac
        status=0
        ./sites "$case_name" 2>err || status=$?
        if [ "$status" -lt 128 ] || ! grep -Fxq "assertion failed: missing $case_name" err ||
                ! grep -Fxq "  site: sites.iron:$line" err; then
            echo "$case_name ($mode) should stop at sites.iron:$line, status $status"
            cat err
            exit 1
        fi
    done
done
