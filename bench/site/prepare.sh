#!/usr/bin/env bash
# Build the exact Iron release harness with the newer reference libraries.
# Usage: bash bench/site/prepare.sh /path/to/new-directory [path/to/ironc]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
iron=$(command -v "${2:-ironc}")
iron=$(cd "$(dirname "$iron")" && pwd)/$(basename "$iron")
clang=$("$iron" toolchain path)/bin/clang
"$iron" --version
mkdir "${1:?expected a new scratch directory}"
cd "$1"
mkdir work deps data
git -C "$here/../.." archive 927ecf1f375f753fa1b227a17cd07cb3d8ff8b45 bench/json | tar -xf -
src="$PWD/bench/json"

raw=https://raw.githubusercontent.com
corpus=4197c425e857f0ec38e89822fdd0bd9ea21f4daf
simdjson=f86c0e38c6b677358bff7b4dab69ee5b23d6d11e
rapidjson=297637bc0a0f00dc504dbc1a47ebdaa577f8ae19
for name in gsoc-2018 twitter citm_catalog canada; do
    curl -fsSL --retry 3 "$raw/simdjson/simdjson-data/$corpus/jsonexamples/$name.json" -o "data/$name.json"
done
for file in yyjson.c yyjson.h; do
    curl -fsSL --retry 3 "$raw/ibireme/yyjson/0.13.0/src/$file" -o "deps/$file"
done
for file in simdjson.cpp simdjson.h; do
    curl -fsSL --retry 3 "$raw/simdjson/simdjson/$simdjson/singleheader/$file" -o "deps/$file"
done
curl -fsSL --retry 3 "https://codeload.github.com/Tencent/rapidjson/tar.gz/$rapidjson" -o rapidjson.tar.gz
if command -v sha256sum >/dev/null; then
    sha256sum -c "$here/SHA256SUMS"
else
    shasum -a 256 -c "$here/SHA256SUMS"
fi
tar -xzf rapidjson.tar.gz --strip-components=2 -C deps "rapidjson-$rapidjson/include/rapidjson"

cd work
for name in count filter; do
    "$iron" build --release "$here/$name.iron" -o "$PWD/$name"
done
"$iron" build --release "$src/bench_iron.iron" -o "$PWD/bench_iron"

cc=("$clang")
if [[ $(uname) == Darwin ]]; then
    cc+=(-isysroot "$(xcrun --show-sdk-path)")
fi
cxx=("${cc[@]}" --driver-mode=g++ -O3 -std=c++17 -I../deps)
"${cc[@]}" -O3 -c ../deps/yyjson.c -o yyjson.o
"${cxx[@]}" -c "$src/bench_ref.cpp" -o ref.o
"${cxx[@]}" -c ../deps/simdjson.cpp -o simdjson.o
"${cxx[@]}" ref.o simdjson.o yyjson.o -o bench_ref

"${cxx[@]}" "$here/filter.cpp" simdjson.o -o filter_simdjson
rustc --version
cargo build --release --locked --manifest-path "$here/memchr/Cargo.toml" --target-dir "$PWD/target"
cp target/release/count-memchr count_memchr
