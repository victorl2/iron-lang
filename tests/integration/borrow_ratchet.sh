#!/usr/bin/env bash
# Verified code only grows (#1128, manual 6.9.18): reasons on vouches,
# the ratchet in iron.toml, unneeded vouches under it, and
# `borrow_check = "changed"` against a git revision.
# Usage: borrow_ratchet.sh IRON_BIN
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
BIN="$(dirname "${IRON}")"
export PATH="${BIN}:${PATH}"
WORK="$(mktemp -d -t iron-borrow-ratchet-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
codes() { grep -o '^\(error\|warning\|note\)\[[EW][0-9]*\]' | sort | uniq | tr '\n' ' '; }
git_() { git -c user.name=t -c user.email=t@example.com -c commit.gpgsign=false "$@"; }

mkdir -p "${WORK}/app/src"
cd "${WORK}/app"
manifest() {   # $1: borrow_check, $2: the [borrow] table's lines
printf '[package]\nname = "app"\nversion = "0.1.0"\nborrow_check = "%s"\n\n[borrow]\n%s\n' "$1" "$2" > iron.toml
}
program() {   # $1: grow's vouch line, $2: calm's vouch line, $3: calm's body
cat > src/main.iron <<IRON
$1
func grow(var xs: [Int]) {
    for x in xs {
        add(xs, x)
    }
}

$2
func calm(var xs: [Int]) -> Int {
    $3
}

func main() {
    var xs = [1, 2]
    grow(xs)
    println("{calm(xs)}")
}

func add(var xs: [Int], x: Int) {
    xs.push(x)
}
IRON
}
CALM='xs.push(0)
    return xs.len()'
BAD_CALM='for y in xs {
        add(xs, y)
    }
    return xs.len()'

# ── Reasons on vouches ───────────────────────────────────────────────────
manifest on 'vouch_reasons = true'
program '//iron:noborrow' '//iron:noborrow: kept until the copy is verified' "${CALM}"
out="$(iron check 2>&1)" && { echo "${out}"; fail "a vouch without a reason passes"; }
[ "$(codes <<< "${out}")" = "error[E0393] " ] || { echo "${out}"; fail "reasons: got $(codes <<< "${out}")"; }
grep -q '`//iron:noborrow` on `grow` gives no reason' <<< "${out}" || { echo "${out}"; fail "E0393 message"; }
grep -q 'src/main.iron:1' <<< "${out}" || { echo "${out}"; fail "E0393 is not at the directive"; }
out="$(iron build 2>&1)" && { echo "${out}"; fail "iron build passes a vouch without a reason"; }
grep -q 'error\[E0393\]' <<< "${out}" || { echo "${out}"; fail "iron build: no E0393"; }

program '//iron:noborrow: pushes while it iterates, on purpose' '//iron:noborrow: kept until the copy is verified' "${CALM}"
out="$(iron check 2>&1)" || { echo "${out}"; fail "vouches with reasons fail"; }
iron fmt > /dev/null 2>&1
grep -q '^//iron:noborrow: pushes while it iterates, on purpose$' src/main.iron || fail "fmt changed the reason"
out="$(iron check --report-borrow 2>&1)" || { echo "${out}"; fail "report"; }
grep -q 'vouch: pushes while it iterates, on purpose$' <<< "${out}" || { echo "${out}"; fail "report: grow's reason"; }
grep -q 'vouch: kept until the copy is verified; not needed: the checker finds nothing in it' <<< "${out}" \
    || { echo "${out}"; fail "report: calm's vouch is not needed"; }
out="$(iron check --report-borrow=json 2>&1)" || { echo "${out}"; fail "json report"; }
grep -q '"name": "calm".*"vouch": {"reason": "kept until the copy is verified", "needed": false, "new": false}' <<< "${out}" \
    || { echo "${out}"; fail "json: calm's vouch"; }
grep -q '"name": "grow".*"needed": true' <<< "${out}" || { echo "${out}"; fail "json: grow's vouch"; }

manifest on 'vouch_reasons = "issue"'
out="$(iron check 2>&1)" && { echo "${out}"; fail "a vouch naming no issue passes"; }
[ "$(grep -c 'names no issue' <<< "${out}")" = 2 ] || { echo "${out}"; fail "issue: two vouches name none"; }
program '//iron:noborrow: #12 pushes while it iterates' '//iron:noborrow: see https://example.com/i/3' "${CALM}"
out="$(iron check 2>&1)" || { echo "${out}"; fail "vouches naming issues fail"; }

manifest on 'vouch_reasons = maybe'
out="$(iron check 2>&1)" && fail "an invalid vouch_reasons passes"
grep -q 'vouch_reasons must be true, false or "issue"' <<< "${out}" || { echo "${out}"; fail "vouch_reasons message"; }
manifest on 'min_verified = -3'
out="$(iron check 2>&1)" && fail "a negative ratchet passes"
grep -q 'min_verified must be a whole number' <<< "${out}" || { echo "${out}"; fail "ratchet value message"; }

# ── The ratchet, and unneeded vouches under it ───────────────────────────
manifest on 'min_verified = 0'
out="$(iron check 2>&1)" && { echo "${out}"; fail "an unneeded vouch passes under the ratchet"; }
[ "$(codes <<< "${out}")" = "error[E0394] note[E0392] " ] || { echo "${out}"; fail "unneeded: got $(codes <<< "${out}")"; }
grep -q '`//iron:noborrow` on `calm` is not needed' <<< "${out}" || { echo "${out}"; fail "E0394 message"; }
grep -q 'more than `min_verified = 0`' <<< "${out}" || { echo "${out}"; fail "the ratchet does not offer to rise"; }
grep -q 'iron check --update-ratchet' <<< "${out}" || { echo "${out}"; fail "no --update-ratchet help"; }

program '//iron:noborrow: #12 pushes while it iterates' '' "${CALM}"
out="$(iron check 2>&1)" || { echo "${out}"; fail "a note fails the ratchet"; }
iron check --update-ratchet > update.out 2>&1 || { cat update.out; fail "--update-ratchet"; }
grep -q '^Updated iron.toml: min_verified = [1-9]' update.out || { cat update.out; fail "update message"; }
verified="$(sed -n 's/^min_verified = //p' iron.toml)"
full="$(sed -n 's/^min_fully_verified = //p' iron.toml)"
report="$(iron check --report-borrow 2>&1)"
grep -q "^package: ${verified} verified, 1 vouched" <<< "${report}" || { echo "${report}"; cat iron.toml; fail "min_verified is not the count"; }
[ -n "${full}" ] || { cat iron.toml; fail "min_fully_verified was not added"; }
grep -q '^\[borrow\]$' iron.toml && grep -q '^name = "app"$' iron.toml || { cat iron.toml; fail "update lost the manifest"; }
out="$(iron check 2>&1)" || { echo "${out}"; fail "check after the update"; }
[ -z "$(codes <<< "${out}")" ] || { echo "${out}"; fail "notes after the update"; }

# Code that is not enforced can lose its stamp; the ratchet still sees it.
manifest off "min_verified = ${verified}
min_fully_verified = ${full}"
program '//iron:noborrow: #12 pushes while it iterates' '' "${BAD_CALM}"
out="$(iron check 2>&1)" && { echo "${out}"; fail "a lower count passes"; }
grep -q "error\[E0392\]: the package has $((verified - 1)) verified functions, fewer than \`min_verified = ${verified}\`" <<< "${out}" \
    || { echo "${out}"; fail "E0392 message"; }
grep -q 'iron.toml:[0-9]' <<< "${out}" || { echo "${out}"; fail "E0392 is not at the setting"; }
iron check --update-ratchet > /dev/null 2>&1
grep -q "^min_verified = ${verified}$" iron.toml || { cat iron.toml; fail "--update-ratchet lowered the ratchet"; }
out="$(iron build 2>&1)" || { echo "${out}"; fail "the ratchet is for iron check, not build"; }
iron check --update-ratchet --no-such 2>/dev/null && fail "unknown flag accepted"

# ── borrow_check = "changed" ─────────────────────────────────────────────
rm -rf "${WORK}/app"
mkdir -p "${WORK}/app/src"
cd "${WORK}/app"
git_ init -q .
manifest changed ''
printf 'target/\n' > .gitignore
cat > src/main.iron <<'IRON'
func legacy(var xs: [Int]) {
    for x in xs {
        add(xs, x)
    }
}

func fresh(var xs: [Int]) {
    add(xs, 1)
}

func main() {
    var xs = [1, 2]
    legacy(xs)
    fresh(xs)
}

pub func add(var xs: [Int], x: Int) {
    xs.push(x)
}
IRON
git_ add -A && git_ commit -qm base
out="$(iron check 2>&1)" || { echo "${out}"; fail "changed: unchanged code is enforced"; }
# Changing `fresh` enforces it, and only it.
sed -i.bak 's/^    add(xs, 1)$/    for x in xs {\n        add(xs, x)\n    }/' src/main.iron
rm -f src/main.iron.bak
out="$(iron check 2>&1)" && { echo "${out}"; fail "changed: a changed function is not enforced"; }
[ "$(grep -c '^error\[E0377\]' <<< "${out}")" = 1 ] || { echo "${out}"; fail "changed: one error, in fresh"; }
grep -q 'src/main.iron:9' <<< "${out}" || { echo "${out}"; fail "changed: the error is not in fresh"; }
# Committed: against HEAD nothing changed, against the base it did.
git_ commit -qam change
out="$(iron check 2>&1)" || { echo "${out}"; fail "changed: committed change still enforced against HEAD"; }
out="$(iron check --borrow-base=HEAD~1 2>&1)" && { echo "${out}"; fail "changed: --borrow-base"; }
grep -q 'src/main.iron:9' <<< "${out}" || { echo "${out}"; fail "changed: --borrow-base error"; }
out="$(iron check --borrow-base HEAD~1 2>&1)" && { echo "${out}"; fail "changed: --borrow-base REV"; }
grep -q 'src/main.iron:9' <<< "${out}" || { echo "${out}"; fail "changed: --borrow-base REV error"; }
# A file git does not track yet is new code.
printf 'func extra(var xs: [Int]) {\n    for x in xs {\n        add(xs, x)\n    }\n}\n' > src/extra.iron
out="$(iron check 2>&1)" && { echo "${out}"; fail "changed: an untracked file is not enforced"; }
grep -q 'src/extra.iron:3' <<< "${out}" || { echo "${out}"; fail "changed: untracked file error"; }
# A new vouch is pointed out; one that was there is not.
printf '//iron:noborrow: #7 grows on purpose\n' | cat - src/extra.iron > src/extra.tmp && mv src/extra.tmp src/extra.iron
out="$(iron check 2>&1)" || { echo "${out}"; fail "changed: vouched new code"; }
grep -q 'note\[E0393\]: `extra` is newly vouched for: #7 grows on purpose' <<< "${out}" || { echo "${out}"; fail "new vouch note"; }
out="$(iron check --report-borrow=json 2>&1)"
grep -q '"name": "extra".*"new": true' <<< "${out}" || { echo "${out}"; fail "json: new vouch"; }
out="$(iron build 2>&1)" || { echo "${out}"; fail "changed: iron build"; }
grep -q 'newly vouched' <<< "${out}" && { echo "${out}"; fail "iron build reports new vouches"; }
# A flag overrides the setting.
out="$(iron check --borrow-check=on 2>&1)" && { echo "${out}"; fail "--borrow-check=on keeps changed"; }
grep -q 'src/main.iron:3' <<< "${out}" || { echo "${out}"; fail "--borrow-check=on: legacy"; }
out="$(iron check --borrow-base='HEAD;true' 2>&1)" && fail "a revision with shell text passes"
grep -q "is not a git revision" <<< "${out}" || { echo "${out}"; fail "bad revision message"; }
out="$(iron check --borrow-base=no-such-rev 2>&1)" && fail "an unknown revision passes"
grep -q "git could not" <<< "${out}" || { echo "${out}"; fail "unknown revision message"; }
rm -rf .git
out="$(iron check 2>&1)" && fail "changed outside git passes"
grep -q "git could not" <<< "${out}" || { echo "${out}"; fail "outside git message"; }

echo "borrow_ratchet OK"
