#!/usr/bin/env bash
# The build manifest (#3272, manual 10.8): `iron build --build-manifest`
# records what a program was built from.
#
#   - two builds of the same inputs give the same bytes, also from a copy of
#     the package in another directory, without the object cache and with the
#     borrow checker on;
#   - it is JSON, each digest of a file is the one sha256sum gives, and it
#     holds no path of the machine;
#   - changing one source, one vendored file, the manifest, a file read at
#     compile time, one flag, the CPU, the target's kind, a float option, a
#     library, the runtime or the compiler changes the entry that names it
#     and no other;
#   - `--check-build-manifest` passes on the same build, names each entry
#     that differs otherwise, and writes nothing;
#   - a build without the flag removes the record of the program it
#     replaces, and a file that is no manifest is never replaced;
#   - the wrong uses are errors.
#
# Usage: build_manifest.sh IRON_BIN REPO_ROOT
set -uo pipefail
IRON="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
IRONC="$(dirname "${IRON}")/ironc"
WORK="$(mktemp -d -t iron-build-manifest-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
unset IRON_CFLAGS IRON_CC_FLAGS CPATH IRON_BORROW_AUDIT
fail() { echo "FAIL: $*"; exit 1; }
passes() { out="$("$@" 2>&1)" || { echo "${out}"; fail "failed: $*"; }; }
stops() {
    local re=$1; shift
    if out="$("$@" 2>&1)"; then echo "${out}"; fail "succeeded: $*"; fi
    grep -qE -- "${re}" <<< "${out}" || { echo "${out}"; fail "no '${re}' from: $*"; }
}
sha() { python3 -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"; }
# entry SECTION NAME [FILE]: the value, or "-".
entry() {
    python3 -c 'import json,sys; print(json.load(open(sys.argv[3]))[sys.argv[1]].get(sys.argv[2], "-"))' \
        "$1" "$2" "${3:-target/app.manifest.json}"
}
# only WANT FILE: the entries that differ from base.json are WANT.
only() {
    got="$(python3 - "${WORK}/base.json" "$2" <<'PY'
import json, sys
a, b = (json.load(open(p)) for p in sys.argv[1:])
a.pop("format"), b.pop("format")
print(" ".join(f"{s}.{n}" for s in a for n in sorted(a[s].keys() | b[s].keys())
               if a[s].get(n) != b[s].get(n)))
PY
)"
    [ "${got}" = "$1" ] || fail "changed '${got}', wanted '$1'"
}

mkdir -p "${WORK}/one/app/src/data" "${WORK}/one/app/vendor/csv"
cd "${WORK}/one/app"
cat > iron.toml <<'TOML'
[package]
name = "app"
version = "0.1.0"
TOML
cat > src/main.iron <<'IRON'
val TABLE = comptime read_file("data/table.txt")

func main() {
    println("{ticks()} {csv_fields()} {TABLE.len()}")
}
IRON
printf 'pub func ticks() -> Int { return 240 }' > src/prices.iron   # no line break at the end
printf 'a,b\n' > src/data/table.txt
printf '[package]\nname = "csv"\nversion = "1.0.0"\n' > vendor/csv/iron.toml
printf 'pub func csv_fields() -> Int { return 2 }\n\n' > vendor/csv/csv.iron
M=target/app.manifest.json

# 1. The record, and that it repeats.
passes "${IRON}" build --build-manifest
[ "$(./target/app)" = "240 2 4" ] || fail "the program printed '$(./target/app)'"
cp "${M}" "${WORK}/base.json"
[ "$(entry sources src/main.iron)" = "$(sha src/main.iron)" ] || fail "digest of src/main.iron"
[ "$(entry sources src/prices.iron)" = "$(sha src/prices.iron)" ] || fail "digest of src/prices.iron"
[ "$(entry vendor vendor/csv/csv.iron)" = "$(sha vendor/csv/csv.iron)" ] || fail "digest of csv.iron"
[ "$(entry configuration iron.toml)" = "$(sha iron.toml)" ] || fail "digest of iron.toml"
[ "$(entry configuration vendor/csv/iron.toml)" = "$(sha vendor/csv/iron.toml)" ] || fail "vendored iron.toml"
[ "$(entry read_files src/data/table.txt)" = "$(sha src/data/table.txt)" ] || fail "digest of table.txt"
[ "$(entry compiler sha256)" = "$(sha "${IRONC}")" ] || fail "digest of ironc"
passes "${IRONC}" --version
grep -qF "$(entry compiler version)" <<< "${out}" || fail "the version is not ironc's"
[ "$(entry numerics fp_contract)" = off ] || fail "fp_contract"
passes "${IRON}" build --build-manifest --no-c-cache
cmp "${M}" "${WORK}/base.json" || fail "a second build gave another manifest"
cp -r "${WORK}/one/app" "${WORK}/copy"
(cd "${WORK}/copy" && rm -rf target && passes "${IRON}" build --build-manifest) || exit 1
cmp "${WORK}/copy/${M}" "${WORK}/base.json" || fail "a copy elsewhere gave another manifest"
for word in "${WORK}" "${ROOT}" "${HOME:-/nonexistent-home}"; do
    grep -qF -- "${word}" "${M}" && fail "the manifest names ${word}"
done

# 2. The check: equal, and nothing written.
rm target/app
passes "${IRON}" build --check-build-manifest="${M}"
grep -q "This build is the one recorded in" <<< "${out}" || fail "no word of the match: ${out}"
[ ! -e target/app ] || fail "the check built the program"
cmp "${M}" "${WORK}/base.json" || fail "the check changed the manifest"

# 3. One change, one entry. change WANT WORD EDIT FLAGS...: runs EDIT on a copy
# of the package; --check-build-manifest with FLAGS then says that the entry
# WANT is WORD (changed, added, removed), and names no other. built does the
# same with the manifest of a real build.
fresh() {
    rm -rf "${WORK}/try"; cp -r "${WORK}/one/app" "${WORK}/try"
    cd "${WORK}/try" || exit 1
    eval "$1"
}
change() {
    local want=$1 word=$2 edit=$3; shift 3
    fresh "${edit}"
    stops "^  ${want%%.*} \"${want#*.}\" ${word}: " "${IRON}" build --check-build-manifest="${WORK}/base.json" "$@"
    [ "$(grep -c '^  [a-z_]* "' <<< "${out}")" = 1 ] || { echo "${out}"; fail "more than one entry for ${want}"; }
    cd "${WORK}/one/app" || exit 1
}
built() {
    local want=$1 edit=$2; shift 2
    fresh "${edit}"
    passes "${IRON}" build --build-manifest "$@"
    only "${want}" "${M}"
    cd "${WORK}/one/app" || exit 1
}
built sources.src/prices.iron "echo >> src/prices.iron"
change sources.src/prices.iron changed "echo >> src/prices.iron"
change sources.src/more.iron added "echo 'func more() -> Int { return 1 }' > src/more.iron"
change vendor.vendor/csv/csv.iron changed "echo '// x' >> vendor/csv/csv.iron"
change configuration.vendor/csv/iron.toml changed "echo '# x' >> vendor/csv/iron.toml"
change configuration.iron.toml changed "echo '# x' >> iron.toml"
change read_files.src/data/table.txt changed "echo c,d >> src/data/table.txt"
built flags.profile : --release
change flags.profile changed : --release
change configuration.vendor/csv/iron.toml removed "rm vendor/csv/iron.toml"
change flags.borrow_check changed : --borrow-check=strict
change flags.optimize changed : --no-optimize
change flags.debug_build changed : --debug-build
change flags.warnings_as_errors changed : --warnings-as-errors
change target.output changed : --test
change numerics.simd changed : --simd=off
change libraries.m added : -lm
export IRON_CFLAGS="-DLIMIT=3 -I${WORK}/one"
built environment.IRON_CFLAGS :
cd "${WORK}/try" && [ "$(entry environment IRON_CFLAGS)" = "-DLIMIT=3 -I<path>" ] || fail "IRON_CFLAGS"
cd "${WORK}/one/app" || exit 1
export IRON_CFLAGS="-fno-math-errno"
change numerics.float_options changed :
export IRON_CFLAGS="-ffast-math"   # it sets -ffp-contract too
built "numerics.float_options numerics.fp_contract" :
[ "$(entry numerics fp_contract "${WORK}/try/${M}")" = fast ] || fail "fp_contract under -ffast-math"
export IRON_CFLAGS="-ffp-contract=fast"
change numerics.fp_contract changed :
unset IRON_CFLAGS
if [ "$(uname -m)" = x86_64 ]; then
    built numerics.cpu : --target-cpu=x86-64-v2
    cd "${WORK}/try" && [ "$(entry numerics cpu)" = "x86-64-v2: sse4.2" ] || fail "the CPU: $(entry numerics cpu)"
    cd "${WORK}/one/app" || exit 1
fi
# The runtime: a copy of the library with one line more.
mkdir "${WORK}/lib"
cp -r "${ROOT}/src/runtime" "${ROOT}/src/stdlib" "${ROOT}/src/vendor" "${ROOT}/src/diagnostics" "${ROOT}/src/util" "${WORK}/lib"
export IRON_LIB_DIR="${WORK}/lib"
passes "${IRON}" build --check-build-manifest="${WORK}/base.json"
echo '// x' >> "${WORK}/lib/runtime/iron_rc.c"
change runtime.runtime changed :
unset IRON_LIB_DIR

# 4. A library is recorded by content, not by the directory it is in.
mkdir "${WORK}/libs" "${WORK}/libs2"
printf '!<arch>\n' > "${WORK}/libs/libticks.a"
cp "${WORK}/libs/libticks.a" "${WORK}/libs2"
built libraries.ticks : "-L${WORK}/libs" -lticks
[ "$(entry libraries ticks "${WORK}/try/${M}")" = "$(sha "${WORK}/libs/libticks.a")" ] || fail "digest of libticks.a"
passes "${IRON}" build --check-build-manifest="${WORK}/try/${M}" "-L${WORK}/libs2" -lticks

# 5. Supplied values: many of them, in the record and not in the check.
values=()
for i in $(seq 10 40); do values+=("--build-manifest-value=seed.${i}=${i}"); done
passes "${IRON}" build --build-manifest="${WORK}/run.json" "${values[@]}" \
    '--build-manifest-value=calendar=B3 "2026"' --build-manifest-value=workers=4
[ "$(entry supplied calendar "${WORK}/run.json")" = 'B3 "2026"' ] || fail "supplied value"
[ "$(entry supplied seed.40 "${WORK}/run.json")" = 40 ] || fail "a supplied value was lost"
[ ! -e "${M}" ] || fail "the record of the program that was replaced is still there"
passes "${IRON}" build --check-build-manifest="${WORK}/run.json"

# 6. A stale record goes, and another file stays.
passes "${IRON}" build --build-manifest
passes "${IRON}" build
[ ! -e "${M}" ] || fail "a build without the flag left the old record"
echo '{"mine": 1}' > "${M}"
passes "${IRON}" build
grep -q mine "${M}" || fail "a file that is no manifest was removed"
stops "is not a build manifest; it was not replaced" "${IRON}" build --build-manifest
stops "is not a build manifest as iron writes it" "${IRON}" build --check-build-manifest="${M}"
cp src/main.iron "${WORK}/main.copy"
stops "it was not replaced" "${IRON}" build --build-manifest=src/main.iron
cmp src/main.iron "${WORK}/main.copy" || fail "a source was replaced"
sed 's/iron-build-manifest 1/iron-build-manifest 0/' "${WORK}/base.json" > "${WORK}/old.json"
stops "has another format" "${IRON}" build --check-build-manifest="${WORK}/old.json"
head -20 "${WORK}/base.json" > "${WORK}/cut.json"
stops "is not a build manifest as iron writes it" "${IRON}" build --check-build-manifest="${WORK}/cut.json"
stops "cannot read the build manifest" "${IRON}" build --check-build-manifest="${WORK}/none.json"

# 7. One file, a library package, and the compiler's own digest.
cp "${WORK}/main.copy" one.iron
sed -i.bak 's/{ticks()} {csv_fields()} //; s#data/table#src/data/table#' one.iron
passes "${IRON}" build one.iron -o "${WORK}/one.out" --build-manifest
[ "$(entry sources one.iron "${WORK}/one.out.manifest.json")" = "$(sha one.iron)" ] || fail "single file"
[ "$(entry read_files src/data/table.txt "${WORK}/one.out.manifest.json")" = "$(sha src/data/table.txt)" ] \
    || fail "file read by a single file"
if [ "$(uname -s)" = Linux ]; then
    mkdir "${WORK}/bin"
    { cat "${IRONC}"; echo x; } > "${WORK}/bin/ironc"
    chmod +x "${WORK}/bin/ironc"
    IRON_LIB_DIR="${ROOT}/src" stops '^  compiler "sha256" changed: ' \
        "${WORK}/bin/ironc" build one.iron --check-build-manifest="${WORK}/one.out.manifest.json"
    [ "$(grep -c '^  [a-z_]* "' <<< "${out}")" = 1 ] || { echo "${out}"; fail "more than the compiler changed"; }
fi
mkdir -p "${WORK}/lib_pkg/src"
printf '[package]\nname = "ticks"\nversion = "0.1.0"\ntype = "lib"\n' > "${WORK}/lib_pkg/iron.toml"
printf 'pub func half(n: Int) -> Int { return n / 2 }\n' > "${WORK}/lib_pkg/src/lib.iron"
(cd "${WORK}/lib_pkg" && passes "${IRON}" build --build-manifest &&
    [ "$(entry target output target/libticks.a.manifest.json)" = archive ]) || fail "library package"

# 8. Wrong uses.
stops "belongs to the build command" "${IRONC}" run one.iron --build-manifest
stops "does not go with --emit-c" "${IRONC}" build one.iron --build-manifest --emit-c
stops "does not go with --check-build-manifest" "${IRONC}" build one.iron --build-manifest --check-build-manifest=x
stops "needs --build-manifest" "${IRONC}" build one.iron --build-manifest-value=a=1
stops "takes NAME=VALUE" "${IRONC}" build one.iron --build-manifest --build-manifest-value=a
stops "takes NAME=VALUE" "${IRONC}" build one.iron --build-manifest --build-manifest-value=a=1 --build-manifest-value=a=2
stops "takes a file" "${IRONC}" build one.iron --build-manifest=
stops "not available for the web target" "${IRONC}" build one.iron --build-manifest --target=web
echo "build_manifest OK"
