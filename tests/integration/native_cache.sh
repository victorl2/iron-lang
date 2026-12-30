#!/usr/bin/env bash
# Keep the driver's path, inode, timestamp and arguments identical. Model
# a shared cache on two hosts by varying the expansion of native inside
# the driver. No program for a simulated CPU needs to run.
set -euo pipefail
case $(uname -m) in
    x86_64) named=x86-64 ;;
    arm64|aarch64) named=armv8-a ;;
    *) exit 77 ;;
esac
ironc=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export REAL_TC
REAL_TC=$("$ironc" toolchain path)
export IRON_TOOLCHAIN="$tmp/toolchain" IRON_CACHE_DIR="$tmp/cache"
export IRON_BUILD_KEY_DIR="$tmp/keys" IRON_BUILD_KEY_FILE="$tmp/key"
unset IRON_NO_CACHE IRON_NO_C_CACHE IRON_CC_FLAGS IRON_CFLAGS
mkdir -p toolchain/bin keys
ln -s "$REAL_TC/toolchain.txt" "$REAL_TC/lib" toolchain/
cat >toolchain/bin/clang <<'DRIVER'
#!/usr/bin/env bash
set -eu
args=()
for arg in "$@"; do
    case "$arg:$MODEL" in
        '-###:fail') exit 1 ;;
        '-###:empty') exit 0 ;;
        -march=native:a) args+=(-march=x86-64 -mno-avx) ;;
        -march=native:b) args+=(-march=x86-64 -mavx) ;;
        -mcpu=native:a) args+=(-mcpu=generic+nocrc) ;;
        -mcpu=native:b) args+=(-mcpu=generic+crc) ;;
        *) args+=("$arg") ;;
    esac
done
exec "$REAL_TC/bin/clang" "${args[@]}"
DRIVER
chmod +x toolchain/bin/clang
echo 'func main() { println("hello") }' >hello.iron

build() {
    rm -f key
    if ! MODEL=$1 "$ironc" build --verbose --target-cpu="$2" hello.iron -o hello >out 2>log; then
        tail -15 log
        exit 1
    fi
    dir=$(sed -nE 's/^note: C object cache: .* compiled \((.*)\)$/\1/p' log)
    if [[ $1 == fail || $1 == empty ]]; then
        [[ ! -s key && -z $dir && -x hello ]]
        return
    fi
    read -r key state < key
    echo "$1 $2 $key ${state:-linked} $dir"
    [[ -n $key && -n $dir ]]
}

build a native
first=$key
objects=$dir
build b native
[[ $first != "$key" && $objects != "$dir" ]]
build a native
[[ $first == "$key" && $objects == "$dir" ]]
touch "keys/$first.pass"
build b native
[[ $first != "$key" && $objects != "$dir" ]]
build fail native
build empty native
build a "$named"
first=$key
objects=$dir
build b "$named"
[[ $first == "$key" && $objects == "$dir" ]]
