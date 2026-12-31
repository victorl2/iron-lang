#!/bin/sh
# bridge_sources.sh -- a change of the ml bridge is not tested against a
# package built before it (#4019).
#
# The compiler and the tests find a backend package by its bridge ABI number
# alone. A change of src/ml/bridge that keeps IRON_ML_ABI_VERSION would run
# against the installed package, which is the old bridge: a right change
# fails, and a wrong one passes because its code never runs.
#
# src/ml/bridge.sources records, for the ABI number of this tree, the digest
# of the sources of the bridge. A tree whose sources have another digest has
# to raise the number, or to add a line that says why a package of the
# number will still do (a comment changed). build_backend.sh writes the same
# digest into the manifest of a package.
#
#   bridge_sources.sh SRC_DIR                  the tree against its record;
#                                              no compiler, no package needed
#   bridge_sources.sh SRC_DIR --package DIR    the package in DIR was built
#                                              from sources this tree accepts
#   bridge_sources.sh SRC_DIR --record         write the record for a number
#                                              that was just raised
#   bridge_sources.sh SRC_DIR --same-abi WHY   accept the sources under the
#                                              number they have
#
# Exit status: 0 yes, 1 no, 2 usage.
set -u

usage() { echo "usage: bridge_sources.sh SRC_DIR [--package DIR | --record | --same-abi WHY]" >&2; exit 2; }
[ $# -ge 1 ] || usage
src=$1
mode=${2:-check}
record="$src/src/ml/bridge.sources"

abi=$(sed -n 's/^#define IRON_ML_ABI_VERSION \([0-9]*\).*/\1/p' "$src/src/stdlib/iron_ml_abi.h")
digest=$(sh "$src/src/ml/build_backend.sh" --bridge-digest)
if [ -z "$abi" ] || [ -z "$digest" ]; then
    echo "bridge_sources: cannot read the bridge ABI number or its sources in $src" >&2
    exit 1
fi
recorded_abi=$(awk '!/^#/ && NF { print $1; exit }' "$record" 2>/dev/null)
listed() { awk -v a="$abi" -v d="$1" '!/^#/ && $1 == a && $2 == d { found = 1 } END { exit !found }' "$record" 2>/dev/null; }

case "$mode" in
check)
    if listed "$digest"; then
        echo "bridge sources OK: $digest, bridge ABI $abi"
        exit 0
    fi
    if [ "$recorded_abi" = "$abi" ]; then
        cat >&2 <<END
bridge_sources: the sources of the ml bridge changed (src/ml/bridge,
iron_ml_abi.h or iron_ml_ops_abi.h), and IRON_ML_ABI_VERSION is still $abi.
Every installed package of ABI $abi is the old bridge, and the ml tests would
run against it. Raise the number in src/stdlib/iron_ml_abi.h, then
    sh scripts/ml/bridge_sources.sh . --record
or, when a package built before the change will do, for example because only
a comment changed, say why:
    sh scripts/ml/bridge_sources.sh . --same-abi "only a comment changed"
END
    else
        cat >&2 <<END
bridge_sources: src/ml/bridge.sources has no line for bridge ABI $abi with the
digest of this tree ($digest). Write it with
    sh scripts/ml/bridge_sources.sh . --record
END
    fi
    exit 1 ;;
--package)
    [ $# -eq 3 ] || usage
    manifest="$3/manifest.txt"
    if [ ! -f "$manifest" ]; then
        echo "bridge_sources: there is no package in $3" >&2
        exit 1
    fi
    built=$(sed -n 's/^bridge-sources //p' "$manifest")
    if [ -z "$built" ]; then
        # A package of ABI 27 or older was made before the manifest said it.
        built_abi=$(sed -n 's/^bridge-abi //p' "$manifest")
        if [ "${built_abi:-0}" -le 27 ]; then
            echo "bridge sources not known: the package in $3 was made before its manifest named them"
            exit 0
        fi
        built=unknown
    fi
    # The package is of this tree, or of sources the record says will do for
    # it. A tree whose own sources are not recorded takes its own only.
    if [ "$built" = "$digest" ] || { listed "$digest" && listed "$built"; }; then
        echo "bridge sources OK: the package was built from $built"
        exit 0
    fi
    cat >&2 <<END
FAIL the ml backend package in $3
was built from other sources of the bridge ($built) than this tree's
($digest): the tests would run the old bridge. Build a package of this tree
and test with it:
    sh src/ml/build_backend.sh --prefix DIR        (--flavor cu132 for CUDA)
    IRON_ML_BACKEND=DIR ctest ...
END
    exit 1 ;;
--record)
    if [ "$recorded_abi" = "$abi" ] && ! listed "$digest"; then
        echo "bridge_sources: ABI $abi is recorded already, with other sources; raise the number or use --same-abi" >&2
        exit 1
    fi
    listed "$digest" && { echo "bridge sources OK: already recorded"; exit 0; }
    { sed -n '/^#/p' "$record"; echo "$abi $digest the sources this number was raised for"; } >"$record.new" &&
        mv "$record.new" "$record"
    echo "recorded $digest for bridge ABI $abi" ;;
--same-abi)
    [ $# -eq 3 ] && [ -n "$3" ] || usage
    if [ "$recorded_abi" != "$abi" ]; then
        echo "bridge_sources: ABI $abi has no record yet; use --record" >&2
        exit 1
    fi
    listed "$digest" && { echo "bridge sources OK: already recorded"; exit 0; }
    echo "$abi $digest $3" >>"$record"
    echo "recorded $digest for bridge ABI $abi: $3" ;;
*) usage ;;
esac
