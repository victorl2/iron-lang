#!/usr/bin/env bash
# Committed borrow-check contracts (#1134, manual 6.9.17): `iron check
# --update-contracts` writes iron.borrow, a body that goes beyond its
# contract is an error at the function and not at its callers, and an
# out-of-date file fails `iron check`.
# Usage: borrow_contracts.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-borrow-contracts-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
codes() { grep -o '^\(error\|warning\|note\)\[[EW][0-9]*\]' | sort | uniq | tr '\n' ' '; }

# ── One package, calls between its files read contracts ──────────────────
mkdir -p "${WORK}/app/src"
cd "${WORK}/app"
cat > iron.toml <<'TOML'
[package]
name = "app"
version = "0.1.0"
borrow_check = "on"

[borrow]
contracts = "files"
TOML

shapes() {   # $1: the body of Slot.set
cat > src/shapes.iron <<IRON
pub object P {
    pub val hp: Int
}

pub object Slot {
    var p: ?*P
    pub init() {
        self.p = null
    }
    pub func set(x: *P) {
        $1
    }
    pub func hp() -> Int {
        val q = self.p
        if q != null {
            return q.hp
        }
        return 0
    }
}

pub func stronger(a: *P, b: *P) -> *P {
    if a.hp > b.hp {
        return a
    }
    return b
}
IRON
}
cat > src/main.iron <<'IRON'
func main() {
    var slot = Slot()
    {
        val inner = P(8)
        slot.set(inner)
    }
    println("{slot.hp()}")
}
IRON

shapes 'println("{x.hp}")'
out="$(iron check 2>&1)" || { echo "${out}"; fail "no contract file: the package checks as before"; }
[ -f iron.borrow ] && fail "iron check wrote iron.borrow without --update-contracts"

out="$(iron check --update-contracts 2>&1)" || { echo "${out}"; fail "--update-contracts"; }
grep -q "Updated iron.borrow" <<< "${out}" || { echo "${out}"; fail "no word of the file written"; }
grep -q '^format 11$' iron.borrow || { cat iron.borrow; fail "no format line"; }
grep -q '^rules [0-9][0-9]*$' iron.borrow || { cat iron.borrow; fail "no rules line"; }
grep -qx 'Slot.set(x: \*P) verified full' iron.borrow || { cat iron.borrow; fail "Slot.set contract"; }
grep -qx 'stronger(a: \*P, b: \*P) verified full: a>result, b>result' iron.borrow \
    || { cat iron.borrow; fail "stronger contract"; }
grep -qx 'Slot.init() verified full' iron.borrow || { cat iron.borrow; fail "init contract"; }
grep -q '^main(' iron.borrow && fail "a private function has a contract"
# Sorted, one line each.
grep -v '^#\|^format\|^rules\|^$' iron.borrow > entries.txt
sort -c entries.txt 2>/dev/null || LC_ALL=C sort -c entries.txt || { cat iron.borrow; fail "not sorted"; }
cp iron.borrow first.borrow
out="$(iron check 2>&1)" || { echo "${out}"; fail "a current contract file fails"; }
grep -q 'iron.borrow' <<< "${out}" && { echo "${out}"; fail "a current file is reported"; }
iron check --update-contracts > /dev/null 2>&1
cmp -s iron.borrow first.borrow || fail "the file is not deterministic"

# A body edit widens Slot.set: the error is at Slot.set, not in main.
shapes 'self.p = x'
out="$(iron check 2>&1)" && { echo "${out}"; fail "a widened contract passes"; }
[ "$(codes <<< "${out}")" = "error[E0390] " ] || { echo "${out}"; fail "want only E0390, got $(codes <<< "${out}")"; }
grep -q 'src/shapes.iron:10' <<< "${out}" || { echo "${out}"; fail "E0390 is not at Slot.set"; }
grep -q 'x>self' <<< "${out}" || { echo "${out}"; fail "E0390 does not name what widened"; }
grep -q '11 |         self.p = x' <<< "${out}" && grep -q '`x>self` comes from here' <<< "${out}" \
    || { echo "${out}"; fail "E0390 does not point at the line that widens"; }
grep -q 'update-contracts' <<< "${out}" || { echo "${out}"; fail "E0390 does not give the command"; }
# `iron build` too.
out="$(iron build 2>&1)" && { echo "${out}"; fail "iron build passes a widened contract"; }
grep -q 'E0390' <<< "${out}" || { echo "${out}"; fail "iron build: no E0390"; }

# Updating the contract moves the error to the caller that no longer passes.
iron check --update-contracts > /dev/null 2>&1
grep -q '^Slot.set(x: \*P) verified full: .*x>self' iron.borrow || { cat iron.borrow; fail "updated contract"; }
out="$(iron check 2>&1)" && { echo "${out}"; fail "the caller passes against the new contract"; }
[ "$(codes <<< "${out}")" = "error[E0376] " ] || { echo "${out}"; fail "want E0376 at the caller, got $(codes <<< "${out}")"; }
grep -q 'src/main.iron' <<< "${out}" || { echo "${out}"; fail "E0376 is not in main"; }

# Back to the first body and contract.
shapes 'println("{x.hp}")'
iron check --update-contracts > /dev/null 2>&1
cmp -s iron.borrow first.borrow || fail "updating back does not give the first file"

# A body that does less than its contract: out of date, an error under
# check and a warning under build.
sed -i.bak 's/^        return a$/        return b/' src/shapes.iron
out="$(iron check 2>&1)" && { echo "${out}"; fail "an out-of-date file passes iron check"; }
[ "$(codes <<< "${out}")" = "error[E0391] note[E0390] " ] || { echo "${out}"; fail "narrowed: got $(codes <<< "${out}")"; }
grep -q '`stronger` does less than its contract says, which still states: a>result' <<< "${out}" \
    || { echo "${out}"; fail "narrowing note"; }
grep -q 'iron.borrow` is out of date: 1 contract differs' <<< "${out}" || { echo "${out}"; fail "stale message"; }
out="$(iron build 2>&1)" || { echo "${out}"; fail "iron build fails on an out-of-date file"; }
grep -q 'warning\[W0625\]' <<< "${out}" || { echo "${out}"; fail "iron build: no W0625"; }
shapes 'println("{x.hp}")'
out="$(iron check 2>&1)" || { echo "${out}"; fail "restored body"; }

# A new public function, and a contract for a function that is gone.
cat >> src/shapes.iron <<'IRON'

pub func fresh() -> Int {
    return 1
}
IRON
sed -i.bak 's/^stronger(/strongest(/' iron.borrow
out="$(iron check 2>&1)" && { echo "${out}"; fail "missing and extra contracts pass"; }
grep -q '`fresh` is public and `iron.borrow` states no contract for it' <<< "${out}" || { echo "${out}"; fail "missing contract"; }
grep -q 'states a contract for `strongest(a: \*P, b: \*P)`, which is not a public function' <<< "${out}" \
    || { echo "${out}"; fail "extra contract"; }
grep -q 'out of date: 3 contracts differ' <<< "${out}" || { echo "${out}"; fail "count of stale contracts"; }

# Another rules version: the file is not used and must be written again.
iron check --update-contracts > /dev/null 2>&1
sed -i.bak 's/^rules .*/rules 1/' iron.borrow
out="$(iron check 2>&1)" && { echo "${out}"; fail "a file of other rules passes"; }
grep -q 'was written for borrow format 11 and rules 1' <<< "${out}" || { echo "${out}"; fail "rules message"; }
# A line the compiler does not write.
iron check --update-contracts > /dev/null 2>&1
echo 'Slot.hp() maybe' >> iron.borrow
out="$(iron check 2>&1)" && { echo "${out}"; fail "a malformed file passes"; }
grep -q 'error\[E0391\]: line [0-9]* of `iron.borrow` is not one the compiler writes' <<< "${out}" \
    || { echo "${out}"; fail "malformed message"; }
shapes 'println("{x.hp}")'
iron check --update-contracts > /dev/null 2>&1

# Without `contracts = "files"`, calls within the package read the bodies:
# the widening is still an error at the function, and the caller fails too.
sed -i.bak '/^\[borrow\]/,$d' iron.toml
shapes 'self.p = x'
out="$(iron check 2>&1)" && { echo "${out}"; fail "widened, default setting"; }
[ "$(codes <<< "${out}")" = "error[E0376] error[E0390] " ] || { echo "${out}"; fail "default setting: got $(codes <<< "${out}")"; }
echo '[borrow]' >> iron.toml
echo 'contracts = "modules"' >> iron.toml
out="$(iron check 2>&1)" && fail "an unknown contracts setting passes"
grep -q 'contracts must be "packages" or "files"' <<< "${out}" || { echo "${out}"; fail "setting message"; }

# ── Across packages: a vendored package's contract ────────────────────────
mkdir -p "${WORK}/user/src" "${WORK}/user/vendor/shapes/src"
cd "${WORK}/user/vendor/shapes"
cat > iron.toml <<'TOML'
[package]
name = "shapes"
version = "0.1.0"
type = "lib"
TOML
cat > src/lib.iron <<'IRON'
pub object P {
    pub val hp: Int
}

pub object Slot {
    var p: ?*P
    pub init() {
        self.p = null
    }
    pub func set(x: *P) {
        println("{x.hp}")
    }
    pub func hp() -> Int {
        val q = self.p
        if q != null {
            return q.hp
        }
        return 0
    }
}
IRON
iron check --update-contracts > /dev/null 2>&1 || fail "vendored package: --update-contracts"
[ -f iron.borrow ] || fail "vendored package: no iron.borrow"
cd "${WORK}/user"
cat > iron.toml <<'TOML'
[package]
name = "user"
version = "0.1.0"
borrow_check = "on"
TOML
cp "${WORK}/app/src/main.iron" src/main.iron
out="$(iron check 2>&1)" || { echo "${out}"; fail "consumer of a vendored contract"; }
# The vendored body widens: the error is in the vendored package.
sed -i.bak 's/println("{x.hp}")/self.p = x/' vendor/shapes/src/lib.iron
out="$(iron check 2>&1)" && { echo "${out}"; fail "a widened vendored contract passes"; }
[ "$(codes <<< "${out}")" = "error[E0390] " ] || { echo "${out}"; fail "vendored: got $(codes <<< "${out}")"; }
grep -q 'vendor/shapes/src/lib.iron:10' <<< "${out}" || { echo "${out}"; fail "vendored E0390 location"; }
(cd vendor/shapes && iron check --update-contracts > /dev/null 2>&1)
out="$(iron check 2>&1)" && { echo "${out}"; fail "the consumer passes the new vendored contract"; }
[ "$(codes <<< "${out}")" = "error[E0376] " ] || { echo "${out}"; fail "vendored update: got $(codes <<< "${out}")"; }

# ── Stamps, and the format a library stub states ─────────────────────────
mkdir -p "${WORK}/lib/src"
cd "${WORK}/lib"
cat > iron.toml <<'TOML'
[package]
name = "shapes"
version = "0.1.0"
type = "lib"
TOML
cat > src/lib.iron <<'IRON'
pub object P {
    pub val hp: Int
}

pub object Buf {
    pub val id: Int
}

pub func stronger(a: *P, b: *P) -> *P {
    if a.hp > b.hp {
        return a
    }
    return b
}

pub func grow(var xs: [Int], n: Int) {
    xs.push(n)
}

pub func risky() -> Int {
    val b = heap Buf(7)
    val id = b.id
    free b
    return id
}
IRON
iron check --update-contracts > /dev/null 2>&1 || fail "library: --update-contracts"
iron build > build.log 2>&1 || { cat build.log; fail "library build"; }
STUB=target/shapes.iron-stub
for fn in stronger grow risky; do
    want_stamp="$(grep -B4 "pub func ${fn}(" "${STUB}" | grep '//iron:stamp' | sed 's|.*//iron:stamp ||')"
    want_summary="$(grep -B4 "pub func ${fn}(" "${STUB}" | grep '//iron:summary' | sed 's|.*//iron:summary ||')"
    line="$(grep "^${fn}(" iron.borrow)"
    if [ -n "${want_summary}" ]; then
        case "${line}" in *") ${want_stamp}: ${want_summary}") ;; *) cat "${STUB}" iron.borrow; fail "${fn}: stub and contract differ";; esac
    else
        case "${line}" in *") ${want_stamp}") ;; *) cat "${STUB}" iron.borrow; fail "${fn}: stub and contract differ";; esac
    fi
done
# A stamp below the contract's is an error at the function.
cat > src/lib2.iron <<'IRON'
pub func later() -> Int {
    return 2
}
IRON
iron check --update-contracts > /dev/null 2>&1
cat > src/lib2.iron <<'IRON'
pub func later() -> Int {
    val b = heap Buf(7)
    free b
    return b.id
}
IRON
out="$(iron check 2>&1)" && { echo "${out}"; fail "a lower stamp passes"; }
grep -q 'error\[E0390\]: `later` is `unverified`, where its contract says `verified full`' <<< "${out}" \
    || { echo "${out}"; fail "stamp message"; }

echo "borrow_contracts OK"
