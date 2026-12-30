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
#             the commits below, and a C program for the one billion row
#             challenge
#   deps/     libdeflate 1.27, liblz4 1.10.0, fast_float 9.0.1, simdjson 5.4.1,
#             yyjson 0.13.0, zlib 1.3, libpng 1.6.43, libjpeg-turbo 2.1.5.1 and libwebp 1.3.2,
#             the references of Blood's benchmarks, and the release programs
#             of ripgrep 16.0.0 and jq 1.8.2
#
# The files of the csv suite are written by the generator of Blood's
# repository, which is in Rust: this needs cargo, and so does build.sh.
#
# The Blood compiler is not installed by this script; see README.md.
#
# usage: bench/blood/fetch.sh            prints the directory
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${BLOOD_BENCH_DIR:-$HOME/.cache/iron-blood-bench}
mkdir -p "$dir/data/silesia" "$dir/data/csv" "$dir/src" "$dir/deps"
JSON=https://raw.githubusercontent.com/simdjson/simdjson-data/4197c425e857f0ec38e89822fdd0bd9ea21f4daf/jsonexamples
FLOATS=https://raw.githubusercontent.com/lemire/simple_fastfloat_benchmark/deba245c2bdbb5010b5e672b36cc9373aecc6c1e/data

get() {   # url dest
    if [ ! -f "$2" ]; then
        curl -fsSL --retry 3 -o "$2.part" "$1"
        mv "$2.part" "$2"
    fi
}
checkout() {   # owner/repository commit dest
    if [ ! -d "$3" ]; then
        git init -q "$3.part"
        git -C "$3.part" fetch -q --depth 1 "https://github.com/$1" "$2"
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
get https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz "$dir/deps/lz4-1.10.0.tar.gz"
# (zlib and the picture libraries are those of Blood's image benchmark)
get https://github.com/madler/zlib/releases/download/v1.3/zlib-1.3.tar.xz "$dir/deps/zlib-1.3.tar.xz"
get https://downloads.sourceforge.net/project/libpng/libpng16/1.6.43/libpng-1.6.43.tar.xz "$dir/deps/libpng-1.6.43.tar.xz"
get https://downloads.sourceforge.net/project/libjpeg-turbo/2.1.5.1/libjpeg-turbo-2.1.5.1.tar.gz "$dir/deps/libjpeg-turbo-2.1.5.1.tar.gz"
get https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.3.2.tar.gz "$dir/deps/libwebp-1.3.2.tar.gz"
mkdir -p "$dir/deps/fast_float"
get https://github.com/fastfloat/fast_float/releases/download/v9.0.1/fast_float.h "$dir/deps/fast_float/fast_float.h"
mkdir -p "$dir/deps/simdjson"
for f in simdjson.h simdjson.cpp; do
    get "https://raw.githubusercontent.com/simdjson/simdjson/v5.4.1/singleheader/$f" "$dir/deps/simdjson/$f"
done
checkout anomalyco/blood 427981f4d5a53da52eaa1f70b75170bd23c2de46 "$dir/src/blood"
checkout anomalyco/blood-benchmarks 0e90979cd3e180ba52350dc0aea21c9154237f90 "$dir/src/blood-benchmarks"
[ -f "$dir/data/csv/unicode_utf8.csv" ] ||
    (cd "$dir/src/blood-benchmarks/benches/csv" && cargo run -q --locked --release --bin gen_data -- "$dir/data/csv")
mkdir -p "$dir/deps/yyjson"
for f in yyjson.h yyjson.c; do get "https://raw.githubusercontent.com/ibireme/yyjson/0.13.0/src/$f" "$dir/deps/yyjson/$f"; done
# The two prebuilt tools differ from system to system, so their sums are here.
mkdir -p "$dir/deps/tools"
RG=https://github.com/BurntSushi/ripgrep/releases/download/16.0.0 JQ=https://github.com/jqlang/jq/releases/download/jq-1.8.2
case $(uname -sm) in
    "Darwin arm64")
        rg=ripgrep-16.0.0-aarch64-apple-darwin rg_sum=5a145656d5067144001bfce6648767fd3254599aa736f1ffdb7fb907760b8ca1
        jq=jq-macos-arm64 jq_sum=2d75340ba57a4b4b4c8708a21c2dc8e958a48aaa8bba13b27f77f6e4c0eca07e ;;
    "Linux x86_64")
        rg=ripgrep-16.0.0-x86_64-unknown-linux-musl rg_sum=54268ab4643c00a290a29b0086066d64b3f56236dd805ec64629a86f9bd29fd0
        jq=jq-linux-amd64 jq_sum=b1c22172dd303f3be49e935aa56aa48a8b7a46e0bc838b4997d3bb451495870f ;;
    *) echo "fetch.sh: only macOS on arm64 and Linux on x86-64" >&2; exit 1 ;;
esac
get "$RG/$rg.tar.gz" "$dir/deps/tools/$rg.tar.gz"
get "$JQ/$jq" "$dir/deps/tools/$jq"
printf '%s  %s\n' $rg_sum "deps/tools/$rg.tar.gz" $jq_sum "deps/tools/$jq" > "$dir/deps/tools/SHA256SUMS"
(cd "$dir" && cat "$here/SHA256SUMS" deps/tools/SHA256SUMS > deps/SHA256SUMS && if command -v sha256sum >/dev/null; then sha256sum -c --quiet deps/SHA256SUMS; else shasum -a 256 -c --quiet deps/SHA256SUMS; fi) ||
    { echo "fetch.sh: checksum mismatch (see $dir/deps/SHA256SUMS)" >&2; exit 1; }
[ -d "$dir/deps/libdeflate-1.27" ] || tar -xzf "$dir/deps/libdeflate-1.27.tar.gz" -C "$dir/deps"
[ -d "$dir/deps/lz4-1.10.0" ] || tar -xzf "$dir/deps/lz4-1.10.0.tar.gz" -C "$dir/deps"
for l in zlib-1.3.tar.xz libpng-1.6.43.tar.xz libjpeg-turbo-2.1.5.1.tar.gz libwebp-1.3.2.tar.gz; do
    [ -d "$dir/deps/${l%.tar.*}" ] || tar -xf "$dir/deps/$l" -C "$dir/deps"
done
[ -x "$dir/deps/tools/rg" ] || tar -xzf "$dir/deps/tools/$rg.tar.gz" -C "$dir/deps/tools" --strip-components 1 "$rg/rg"
[ -x "$dir/deps/tools/jq" ] || { cp "$dir/deps/tools/$jq" "$dir/deps/tools/jq"; chmod +x "$dir/deps/tools/jq"; }
# The fastest C program for the one billion row challenge that holds for every
# file of its rules (MIT licence).
checkout austindonisan/1brc 139e41642e25fd0d90011ed84898f7ce2a3af05f "$dir/src/1brc-austindonisan"
echo "$dir"
