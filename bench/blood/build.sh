#!/bin/bash
# build.sh - build the programs of bench/blood into $BLOOD_BENCH_DIR/bin and
# write the archives the decompression cases read.
#
#   IRONC   the Iron compiler (default: ironc on PATH)
#   BLOOD   the Blood compiler (default: blood on PATH); its programs and
#           the baselines are left out when there is none
#   CC CXX  for the C and C++ references (default: cc, c++)
#
# usage: bench/blood/build.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${BLOOD_BENCH_DIR:-$HOME/.cache/iron-blood-bench}
IRONC=${IRONC:-ironc} BLOOD=${BLOOD:-blood} CC=${CC:-cc} CXX=${CXX:-c++}
src=$dir/src/blood tests=$dir/src/blood-benchmarks/benches deps=$dir/deps ws=$dir/ws
mkdir -p "$dir/bin" "$dir/archives"
bin=$(cd "$dir/bin" && pwd)

for p in log_search json_filter json_filter_modes json_stream json_stream_modes floats gzip_files; do
    "$IRONC" build --release "$here/$p.iron" -o "$bin/iron_$p"
done

# A workspace with a copy of the standard library: workspace NAME MEMBER...
workspace() {
    rm -rf "${ws:?}/$1"
    mkdir -p "$ws/$1"
    cp -R "$src/std" "$ws/$1/std"
    local name=$1 list='"std"' m
    shift
    for m in "$@"; do list="$list, \"$m\""; done
    printf 'Workspace {\n    members: [%s]\n}\n' "$list" > "$ws/$name/workspace.blood"
}
blood_build() {   # workspace module output [flag...]
    (cd "$ws/$1" && shift && "$BLOOD" build "$1" --release "${@:3}" -o "$bin/$2")
}
if command -v "$BLOOD" >/dev/null; then
    # The flags are those of Blood's own runs: json with and without
    # --lto=thin, floats the same, zlib and the tools with --release.
    workspace json jsonbench bench_json
    mkdir -p "$ws/json/jsonbench" "$ws/json/bench_json"
    cp "$src/bench/jsonbench/schema.blood" "$src/bench/jsonbench/codecs.blood" "$ws/json/jsonbench/"
    printf 'Package {\n    name: "jsonbench"\n    src: "."\n}\n' > "$ws/json/jsonbench/package.blood"
    cp "$tests"/json/blood/*.blood "$ws/json/bench_json/"
    rm -rf "$ws/float" && mkdir -p "$ws/float" && cp "$tests"/float-url/float/blood/* "$ws/float/"
    workspace zlib bench
    mkdir -p "$ws/zlib/bench" && cp "$tests"/zlib/blood/*.blood "$ws/zlib/bench/"
    workspace tools pkg/regex pkg/walk pkg/verify pkg/binfmt pkg/tar apps/bgrep apps/bjq apps/bdev
    mkdir -p "$ws/tools/pkg" "$ws/tools/apps"
    for p in regex walk verify binfmt tar; do cp -R "$src/pkg/$p" "$ws/tools/pkg/$p"; done
    for p in bgrep bjq bdev; do cp -R "$src/apps/$p" "$ws/tools/apps/$p"; done
    workspace controls controls
    cp -R "$here/blood" "$ws/controls/controls"
    (cd "$ws/json" && "$BLOOD" load .)
    (cd "$ws/float" && "$BLOOD" load .)
    for w in zlib tools controls; do (cd "$ws/$w" && "$BLOOD" load --stage-only .); done
    blood_build json bench_json.main blood-json-rel
    blood_build json bench_json.main blood-json-thin --lto=thin
    blood_build float float_bench.main float_blood_rel
    blood_build float float_bench.main float_blood_thin --lto=thin
    blood_build zlib zdriver.main zlib-blood
    blood_build tools bgrep.main bgrep
    blood_build tools bjq.main bjq
    blood_build controls controls.main blood_controls
else
    echo "build.sh: no Blood compiler ($BLOOD): its programs are not built" >&2
fi

case $(uname -m) in arm64 | aarch64) arch=arm ;; *) arch=x86 ;; esac
lib=$deps/libdeflate-1.27
"$CC" -O3 -DNDEBUG -I"$lib" "$tests/zlib/c/main.c" "$lib"/lib/*.c "$lib/lib/$arch"/*.c -o "$bin/zlib-libdeflate"
"$CXX" -O3 -std=c++17 -DUSE_FAST_FLOAT -I"$deps" "$tests/float-url/float/cpp/main.cpp" -o "$bin/float_fast_float"
for tool in rg jq; do
    if path=$(command -v $tool); then ln -sf "$path" "$bin/$tool"; fi
done

"$bin/zlib-libdeflate" zc 1 6 "$dir/archives" "$dir"/data/silesia/*
"$bin/iron_gzip_files" c 1 6 "$dir/archives" "$dir"/data/silesia/*
