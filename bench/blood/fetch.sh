#!/bin/bash
# fetch.sh - download what bench/blood compares with into $BLOOD_BENCH_DIR
# (default ~/.cache/iron-blood-bench) and check it. Nothing is vendored.
#
#   data/     the inputs of Blood's own benchmarks, checked with SHA256SUMS:
#             simdjson-data @ 4197c425, canada.txt from
#             simple_fastfloat_benchmark @ deba245c, the Silesia corpus, and
#             the log and the records of its command-line suite, which
#             gen_corpus.py writes
#   src/      the Blood sources (v0.0.25) and its benchmark repository, at
#             the commits below
#   deps/     libdeflate 1.27 and fast_float 9.0.1, the references of
#             Blood's benchmarks
#
# The Blood compiler is not installed by this script; see README.md.
#
# usage: bench/blood/fetch.sh            prints the directory
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${BLOOD_BENCH_DIR:-$HOME/.cache/iron-blood-bench}
mkdir -p "$dir/data/silesia" "$dir/src" "$dir/deps"
JSON=https://raw.githubusercontent.com/simdjson/simdjson-data/4197c425e857f0ec38e89822fdd0bd9ea21f4daf/jsonexamples
FLOATS=https://raw.githubusercontent.com/lemire/simple_fastfloat_benchmark/deba245c2bdbb5010b5e672b36cc9373aecc6c1e/data

get() {   # url dest
    if [ ! -f "$2" ]; then
        curl -fsSL --retry 3 -o "$2.part" "$1"
        mv "$2.part" "$2"
    fi
}
checkout() {   # repository commit dest
    if [ ! -d "$3" ]; then
        git init -q "$3.part"
        git -C "$3.part" fetch -q --depth 1 "https://github.com/anomalyco/$1" "$2"
        git -C "$3.part" checkout -q FETCH_HEAD
        mv "$3.part" "$3"
    fi
}
for f in twitter citm_catalog canada gsoc-2018; do get "$JSON/$f.json" "$dir/data/$f.json"; done
get "$FLOATS/canada.txt" "$dir/data/canada.txt"
get https://sun.aei.polsl.pl/~sdeor/corpus/silesia.zip "$dir/data/silesia.zip"
[ -f "$dir/data/silesia/xml" ] || unzip -qo "$dir/data/silesia.zip" -d "$dir/data/silesia"
[ -f "$dir/data/array15m.json" ] || python3 "$here/gen_corpus.py" "$dir/data"
get https://github.com/ebiggers/libdeflate/archive/refs/tags/v1.27.tar.gz "$dir/deps/libdeflate-1.27.tar.gz"
mkdir -p "$dir/deps/fast_float"
get https://github.com/fastfloat/fast_float/releases/download/v9.0.1/fast_float.h "$dir/deps/fast_float/fast_float.h"
(cd "$dir" && if command -v sha256sum >/dev/null; then sha256sum -c --quiet "$here/SHA256SUMS"; else shasum -a 256 -c --quiet "$here/SHA256SUMS"; fi) ||
    { echo "fetch.sh: checksum mismatch (see $here/SHA256SUMS)" >&2; exit 1; }
[ -d "$dir/deps/libdeflate-1.27" ] || tar -xzf "$dir/deps/libdeflate-1.27.tar.gz" -C "$dir/deps"
checkout blood 427981f4d5a53da52eaa1f70b75170bd23c2de46 "$dir/src/blood"
checkout blood-benchmarks 0e90979cd3e180ba52350dc0aea21c9154237f90 "$dir/src/blood-benchmarks"
echo "$dir"
