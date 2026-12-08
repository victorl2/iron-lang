#!/usr/bin/env bash
# Edits that change what a function's check reads without touching the
# function, its callees' bodies or any type it names: a warm cache must
# report what a run without the cache reports.
# Usage: borrow_cache_stale.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
export PATH="$(dirname "${IRON}"):${PATH}"
WORK="$(mktemp -d -t iron-borrow-stale-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
mkdir -p "${WORK}/pkg/src"
cd "${WORK}/pkg"
printf '[package]\nname = "stale"\nversion = "0.1.0"\nborrow_check = "on"\n' > iron.toml

# ── A type starts implementing an interface ───────────────────────────────
# `use` calls `get` through the interface. `Keep.get` hands its argument
# back; while `Keep` is not a `Src`, the call cannot reach it.
source_with() {   # $1: what follows `object Keep `
    cat > src/main.iron <<IRON
object P {
    var hp: Int
    init(hp: Int) {
        self.hp = hp
    }
}
interface Src {
    func get(p: *P) -> *P
}

object Fresh impl Src {
    val own: P
    func get(p: *P) -> *P {
        return &self.own
    }
}

object Keep $1{
    val own: P
    func get(p: *P) -> *P {
        return p
    }
}

func use(var s: Src) -> Int {
    val base = P(1)
    var q: *P = &base
    if base.hp > 0 {
        val t = P(5)
        q = s.get(&t)
    }
    return q.hp
}

func main() {
    var f = Fresh(P(2))
    println("{use(f)}")
}
IRON
}
source_with ""
"${IRON}" check > cold.txt 2>&1 || { cat cold.txt; fail "the first program was rejected"; }
source_with "impl Src "
"${IRON}" check --no-borrow-cache > plain.txt 2>&1 && fail "uncached: the second program was accepted"
grep -q 'E0376' plain.txt || { cat plain.txt; fail "uncached: no E0376"; }
"${IRON}" check > warm.txt 2>&1 && fail "a warm cache accepted a call that reaches Keep.get"
cmp -s plain.txt warm.txt || { diff plain.txt warm.txt | head -20; fail "warm and uncached differ"; }

echo "borrow_cache_stale OK"
