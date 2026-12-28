#!/bin/bash
# build_windows_bundle.sh - build the Iron runtime bundle for windows-x86_64.
#
# A runtime bundle is what `ironc build --target=<target>` links a program
# against (src/cli/rtbundle.c). For Windows it holds:
#
#   lib/iron_rt.lib          the Iron runtime and stdlib, compiled for
#                            x86_64-pc-windows-msvc against the UCRT
#   lib/iron_crt0.obj        the entry point and the few symbols vcruntime
#                            would supply (src/runtime/iron_win_crt0.c)
#   lib/<dll>.lib            import libraries for the system DLLs the runtime
#                            calls (ucrtbase, kernel32, ws2_32, bcrypt), made
#                            with llvm-dlltool from the .def files beside them;
#                            kernel32.lib also carries the fixed list of
#                            functions a C adapter needs (adapter_kernel32)
#   lib/clang_rt.builtins.lib  the compiler builtins
#   lib/iron_tls.lib, libssl.lib, libcrypto.lib
#                            the TLS module against a static OpenSSL, for
#                            programs that import http, websocket, crypto or mysql
#   lib/iron_tls_none.lib    the TLS module without OpenSSL, for the rest
#   lib/raylib.lib           raylib (GLFW on Win32, OpenGL) and Iron's raylib
#                            shim, for programs that import raylib
#
# Every DLL named there ships with Windows 10 and later, so a program links
# with lld-link and runs without the Visual Studio Build Tools or the
# Visual C++ redistributable.
#
# The runtime is compiled against the Windows SDK here, once, so programs
# never are. The .def files list only the symbols the runtime and the entry
# point import, the named UCRT exports, and the kernel32 functions a C
# adapter needs to load a library at run time (adapter_kernel32 below), each
# checked against the DLL's export table.
#
# On a Windows host the script needs the Windows SDK and MSVC headers in
# INCLUDE (a Developer prompt, or ilammy/msvc-dev-cmd in CI) and dumpbin on
# PATH. This is how the published bundle is built.
#
# On a Linux host it needs IRON_WINSDK, the pinned SDK and CRT that
# scripts/toolchain/install_winsdk.sh installs, IRON_WINDOWS_BUILTINS, the
# compiler builtins that scripts/toolchain/install_windows_builtins.sh takes
# from the pinned Windows toolchain, and Wine for the smoke test. The runtime is the same sources compiled by the same clang with
# the same options. Three things differ from the published bundle:
#   - the export tables are read from the SDK's import libraries, not from
#     the DLLs of a Windows installation, so ucrtbase.lib carries the names
#     the SDK declares rather than everything ucrtbase.dll exports, and a
#     function comes from the DLL the SDK names for it (timeBeginPeriod
#     from winmm, where a Windows installation's kernel32 exports it too);
#   - there is no OpenSSL (its Windows build needs nmake): the bundle has no
#     iron_tls.lib, libssl.lib or libcrypto.lib, the manifest says
#     `tls none`, and a program that imports http, websocket, crypto or
#     mysql does not link against it;
#   - the manifest carries a `winsdk` line naming the SDK.
# That bundle exists so the Wine tests run against the runtime of the
# checkout (tests/windows/winrt.py). It is not published. Nothing of the
# SDK may end up in it: scripts/rt/winsdk.py check fails the build otherwise.
#
# usage: scripts/rt/build_windows_bundle.sh <target> <iron-version> <out-dir>
#   target is windows-x86_64
#
# environment:
#   IRON_TOOLCHAIN   the pinned toolchain bundle to compile with (required)
#   IRON_WINSDK      on Linux, the directory install_winsdk.sh filled (required)
#   IRON_WINDOWS_BUILTINS
#                    on Linux, the directory install_windows_builtins.sh
#                    filled (required)
#   IRON_COMMIT      the short commit hash recorded in the manifest
#                    (default: git rev-parse --short=8 HEAD)
#   OPENSSL_VERSION  OpenSSL release for TLS (default 3.5.9)
#   PERL             a native Windows perl for OpenSSL's Configure
#                    (default: Strawberry Perl in C:\Strawberry)
#   NASM             OpenSSL's assembler (default: nasm on PATH, or
#                    C:\Program Files\NASM). The assembly is what gives TLS
#                    and the crypto module AES-NI, SHA extensions and
#                    constant-time AES and GHASH; OPENSSL_NO_ASM=1 builds the
#                    C fallbacks instead (several times slower, and their
#                    table-based AES is not constant time).
#
# Writes <out-dir>/iron-rt-<version>-<target>/ with lib/ and a rt.txt
# manifest, plus the .tar.gz and its .sha256 line next to it.
set -euo pipefail

if [ $# -ne 3 ]; then
    sed -n '2,81p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi
target=$1 version=$2
out=$(mkdir -p "$3" && cd "$3" && pwd)
here=$(cd "$(dirname "$0")/../.." && pwd)
tc=${IRON_TOOLCHAIN:?set IRON_TOOLCHAIN to the pinned toolchain bundle}
tc=$(cd "$tc" && pwd)

case "$target" in
    windows-x86_64) triple=x86_64-pc-windows-msvc; arch=x86_64;;
    *) echo "build_windows_bundle.sh: unknown target $target" >&2; exit 2;;
esac
die() { echo "build_windows_bundle.sh: $*" >&2; exit 1; }
sdk_includes=()
case "$(uname -s)" in
    Linux)
        host=linux exe=
        w() { printf '%s\n' "$1"; }
        sdk=${IRON_WINSDK:?set IRON_WINSDK to the SDK that scripts/toolchain/install_winsdk.sh installed}
        sdk=$(cd "$sdk" && pwd)
        # Only the pinned SDK: the runtime is compiled from the same headers
        # every time.
        [ -f "$sdk/iron-winsdk.txt" ] || die "$sdk was not installed by scripts/toolchain/install_winsdk.sh"
        pinned=$(sed -n 's/^#define IRON_WINSDK_TREE_SHA256 *"\(.*\)".*/\1/p' "$here/src/cli/toolchain_pins.h")
        [ -n "$pinned" ] && [ "$(sed -n 's/^tree //p' "$sdk/iron-winsdk.txt")" = "$pinned" ] \
            || die "$sdk is not the SDK pinned in src/cli/toolchain_pins.h; install it again with scripts/toolchain/install_winsdk.sh"
        builtins_dir=${IRON_WINDOWS_BUILTINS:?set IRON_WINDOWS_BUILTINS to the directory that scripts/toolchain/install_windows_builtins.sh filled}
        for key in llvm bundle; do
            [ "$(sed -n "s/^$key //p" "$builtins_dir/toolchain.txt")" = "$(sed -n "s/^$key //p" "$tc/toolchain.txt")" ] \
                || die "$builtins_dir is not from the Windows toolchain that matches $tc"
        done
        command -v wine >/dev/null || die "wine not on PATH (the smoke test runs the bundle; on Ubuntu the package wine provides it)"
        command -v wineserver >/dev/null || die "wineserver not on PATH (on Ubuntu the package wine provides it)"
        command -v python3 >/dev/null || die "python3 not on PATH"
        # clang's own headers first, as its driver orders them on Windows.
        for inc in "$("$tc/bin/clang" -print-resource-dir)/include" "$sdk/crt/include" \
                   "$sdk/sdk/include/ucrt" "$sdk/sdk/include/shared" "$sdk/sdk/include/um"; do
            [ -d "$inc" ] || die "$inc is missing"
            sdk_includes+=(-isystem "$inc")
        done;;
    *)
        host=windows exe=.exe
        # MS-style tools take -flag:value here: Git Bash rewrites a leading /
        # into a path. Paths inside those options are given in Windows form.
        w() { cygpath -w "$1"; }
        command -v dumpbin >/dev/null || die "dumpbin not on PATH (run from a Developer prompt)";;
esac

llvm=$(sed -n 's/^llvm //p' "$tc/toolchain.txt")
clang="$tc/bin/clang$exe"
nm="$tc/bin/llvm-nm$exe"
name="iron-rt-$version-$target"
dest="$out/$name"
work="$out/work-$target"
rm -rf "$dest" "$work"
mkdir -p "$dest/lib" "$work/objs"

# Programs run directly on Windows and under Wine on Linux, in a prefix of
# this build's own that is removed with it. Wine's server and services are
# started first with no pipe of ours, or they would hold one open after
# the program exits.
if [ "$host" = linux ]; then
    export WINEPREFIX="$work/wineprefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
    stop_wine() { wineserver -k >/dev/null 2>&1 || true; wineserver -w >/dev/null 2>&1 || true; }
    trap stop_wine EXIT
    run_exe() {
        if [ ! -d "$WINEPREFIX" ]; then
            wineserver -p </dev/null >/dev/null 2>&1 || true
            wine wineboot --init </dev/null >/dev/null 2>&1 || die "Wine could not set up its prefix"
        fi
        wine "$@"
    }
else
    run_exe() { "$@"; }
fi

# 1. OpenSSL, static, built once into a cache next to the output. VC-WIN64A
#    static libraries are compiled /MT /Zl (no default CRT named); -GS-
#    drops the stack cookie helpers vcruntime would provide. Its Configure
#    needs a native Windows perl and nmake (from the Developer prompt).
#    Not built on a Linux host: Configure writes an nmake file.
openssl=${OPENSSL_VERSION:-3.5.9}
perl=${PERL:-/c/Strawberry/perl/bin/perl.exe}
cache="$out/cache-$target"
if [ "$host" = linux ]; then
    tls_line="none"
    ossl_prefix=
elif [ "${OPENSSL_NO_ASM:-0}" = 1 ]; then
    asm_flag=no-asm asm_tag=noasm
else
    asm_flag="" asm_tag=asm
    nasm_bin=${NASM:-$(command -v nasm || echo "/c/Program Files/NASM/nasm.exe")}
    [ -x "$nasm_bin" ] || { echo "build_windows_bundle.sh: nasm not found (OpenSSL's assembly needs it; set NASM, or OPENSSL_NO_ASM=1 for the slow C fallbacks)" >&2; exit 1; }
    export PATH="$(dirname "$nasm_bin"):$PATH"
fi
if [ "$host" = windows ]; then
    tls_line="openssl $openssl $asm_tag"
    ossl_prefix="$cache/openssl-$openssl-$asm_tag-install"
fi
if [ "$host" = windows ] && [ ! -f "$ossl_prefix/lib/libssl.lib" ]; then
    echo "== openssl $openssl"
    src="$cache/openssl-$openssl-$asm_tag"
    if [ ! -f "$src/libssl.lib" ]; then
        mkdir -p "$cache"
        rm -rf "$src" "$cache/openssl-$openssl"
        curl -fsSL "https://github.com/openssl/openssl/releases/download/openssl-$openssl/openssl-$openssl.tar.gz" \
            | tar -xz -C "$cache"
        mv "$cache/openssl-$openssl" "$src"
        ( cd "$src" &&
          MSYS2_ARG_CONV_EXCL='*' "$perl" Configure VC-WIN64A no-shared $asm_flag no-tests no-docs no-apps \
              no-dso no-engine no-module -GS- "CC=$(w "$tc/bin/clang-cl.exe")" \
              "--prefix=$(w "$ossl_prefix")" "--openssldir=$(w "$ossl_prefix/ssl")" > "$cache/configure.log" &&
          MSYS2_ARG_CONV_EXCL='*' nmake -nologo build_libs > "$cache/build.log" ) \
            || { tail -30 "$cache/configure.log" "$cache/build.log" 2>/dev/null; exit 1; }
    fi
    # clang-cl keeps the debug info in the objects, so the ossl_static.pdb
    # that install_dev copies is never written; an empty one satisfies it.
    [ -f "$src/ossl_static.pdb" ] || : > "$src/ossl_static.pdb"
    ( cd "$src" && MSYS2_ARG_CONV_EXCL='*' nmake -nologo install_dev > "$cache/install.log" ) \
        || { tail -30 "$cache/install.log"; exit 1; }
fi

# 2. The Iron runtime and stdlib. The same list as the Linux bundle and as
#    build.c compiles into a native program (raylib is built below). _DLL
#    selects the UCRT DLL (ucrtbase) declarations. Keep CodeView records
#    in the objects so a --debug link can put the runtime handle types and
#    debugger helper signatures in the program's PDB.
echo "== iron runtime for $triple"
cflags=(--target="$triple" -std=gnu17 -fwrapv -fno-strict-aliasing -O2 -g -gcodeview
        -D_CRT_SECURE_NO_WARNINGS -D_CRT_NONSTDC_NO_DEPRECATE -D_DLL -D_MT
        -I "$here/src" -I "$here/src/stdlib" -I "$here/src/vendor" ${sdk_includes[@]+"${sdk_includes[@]}"})
sources=$(cd "$here" && ls src/util/stb_ds_impl.c src/util/arena.c src/util/strbuf.c \
    src/runtime/iron_string.c src/runtime/iron_rc.c src/runtime/iron_builtins.c \
    src/runtime/iron_threads.c src/runtime/iron_collections.c src/runtime/iron_net_init.c \
    src/runtime/iron_oom.c src/runtime/iron_fmt.c src/runtime/iron_heap_track.c \
    src/runtime/iron_panic.c src/runtime/iron_leakcheck.c src/runtime/iron_arena_rt.c \
    src/runtime/iron_os.c \
    src/stdlib/iron_math.c src/stdlib/iron_io.c src/stdlib/iron_time.c src/stdlib/iron_log.c \
    src/stdlib/iron_hint.c src/stdlib/iron_net.c src/stdlib/iron_http.c src/stdlib/iron_websocket.c \
    src/stdlib/iron_encoding.c src/stdlib/iron_json.c src/stdlib/iron_regex.c src/stdlib/iron_testing.c \
    src/stdlib/iron_compress.c src/stdlib/iron_compress_zstd.c src/stdlib/iron_compress_lz4.c \
    src/stdlib/iron_compress_zlib.c src/stdlib/iron_compress_inflate.c \
    src/stdlib/iron_compress_inftrees.c src/stdlib/iron_compress_inffast.c)
for s in $sources; do
    o="$work/objs/$(echo "$s" | tr '/' '_' | sed 's/\.c$/.obj/')"
    "$clang" "${cflags[@]}" -c "$here/$s" -o "$o"
done
rm -f "$dest/lib/iron_rt.lib"
"$tc/bin/llvm-lib$exe" -nologo "-out:$(w "$dest/lib/iron_rt.lib")" "$work"/objs/*.obj
mkdir -p "$work/tls"
# The crypto module rides with TLS: it needs the same libcrypto.
for m in tls crypto; do
    "$clang" "${cflags[@]}" -c "$here/src/stdlib/iron_$m.c" -o "$work/tls/iron_${m}_none.obj"
    [ -n "$ossl_prefix" ] || continue
    "$clang" "${cflags[@]}" -DIRON_HAVE_OPENSSL=1 -I "$ossl_prefix/include" \
        -c "$here/src/stdlib/iron_$m.c" -o "$work/tls/iron_$m.obj"
done
"$tc/bin/llvm-lib$exe" -nologo "-out:$(w "$dest/lib/iron_tls_none.lib")" "$work/tls/iron_tls_none.obj" "$work/tls/iron_crypto_none.obj"
# The MySQL client needs libcrypto (auth hashing, RSA) and TLS: it ships in
# the OpenSSL flavour only, which build.c links for a program that imports
# mysql.
if [ -n "$ossl_prefix" ]; then
    "$clang" "${cflags[@]}" -DIRON_HAVE_OPENSSL=1 -I "$ossl_prefix/include" \
        -c "$here/src/stdlib/iron_mysql.c" -o "$work/tls/iron_mysql.obj"
    "$tc/bin/llvm-lib$exe" -nologo "-out:$(w "$dest/lib/iron_tls.lib")" "$work/tls/iron_tls.obj" "$work/tls/iron_crypto.obj" "$work/tls/iron_mysql.obj"
    cp "$ossl_prefix/lib/libssl.lib" "$ossl_prefix/lib/libcrypto.lib" "$dest/lib/"
fi

# raylib: each source is its own translation unit (rlgl.h and glad.h have
# no guards around their implementation sections), as build.c compiles
# them; GLFW picks its Win32 backend.
echo "== raylib"
mkdir -p "$work/raylib"
rl_flags=(--target="$triple" -std=gnu17 -O2 -w -D_DLL -D_MT -D_CRT_SECURE_NO_WARNINGS -DPLATFORM_DESKTOP
          -I "$here/src" -I "$here/src/stdlib" -I "$here/src/vendor"
          -I "$here/src/vendor/raylib" -I "$here/src/vendor/raylib/external/glfw/include"
          ${sdk_includes[@]+"${sdk_includes[@]}"})
for s in src/vendor/raylib/rcore.c src/vendor/raylib/rshapes.c src/vendor/raylib/rtextures.c \
         src/vendor/raylib/rtext.c src/vendor/raylib/rmodels.c src/vendor/raylib/raudio.c \
         src/vendor/raylib/rglfw.c src/stdlib/iron_raylib.c src/stdlib/iron_raylib_layout.c; do
    "$clang" "${rl_flags[@]}" -c "$here/$s" -o "$work/raylib/$(basename "$s" .c).obj"
done
"$tc/bin/llvm-lib$exe" -nologo "-out:$(w "$dest/lib/raylib.lib")" "$work"/raylib/*.obj

# The entry object is compiled without the SDK: it declares what it uses.
"$clang" --target="$triple" -O2 -ffreestanding -nostdinc \
    -isystem "$("$clang" -print-resource-dir)/include" \
    -c "$here/src/runtime/iron_win_crt0.c" -o "$dest/lib/iron_crt0.obj"

# 3. Import libraries. Every symbol the runtime, OpenSSL and the entry point leave
#    undefined, minus what the bundle itself defines, must be exported by
#    one of the system DLLs; it goes into that DLL's .def file.
echo "== import libraries"
inputs=("$work"/objs/*.obj "$work"/tls/*.obj "$work"/raylib/*.obj "$dest/lib/iron_crt0.obj")
[ -z "$ossl_prefix" ] || inputs+=("$dest/lib/libssl.lib" "$dest/lib/libcrypto.lib")
"$nm" --defined-only -j "${inputs[@]}" 2>/dev/null | tr -d '\r' | sort -u > "$work/defined.txt"
"$nm" --undefined-only -j "${inputs[@]}" 2>/dev/null | tr -d '\r' \
    | sed 's/^__imp_//' | sort -u > "$work/undefined.txt"
if [ "$host" = linux ]; then
    builtins_src=$(ls "$builtins_dir"/lib/clang/*/lib/windows/clang_rt.builtins-$arch.lib)
else
    builtins_src="$("$clang" -print-resource-dir)/lib/windows/clang_rt.builtins-$arch.lib"
fi
"$nm" --defined-only -j "$builtins_src" 2>/dev/null | tr -d '\r' | sort -u > "$work/builtins.txt"
# main is the program's own.
comm -23 "$work/undefined.txt" "$work/defined.txt" | comm -23 - "$work/builtins.txt" \
    | grep -vx main > "$work/needed.txt"

# kernel32 functions a C adapter needs to load a foreign DLL at run time,
# shipped whether or not the runtime imports them: library loading, the last
# error, UTF-8/UTF-16 conversion, the performance counter, SRW locks and the
# process queries the repository's adapters use. Each must be exported by
# kernel32.dll itself. tests/windows/adapter_imports.c calls every name, and
# tests/windows/adapter_imports.py reads this array and checks it against the
# list in docs/foreign-libraries.md: keep one name per word.
adapter_kernel32=(LoadLibraryW LoadLibraryExW GetProcAddress FreeLibrary GetLastError
    MultiByteToWideChar WideCharToMultiByte QueryPerformanceCounter QueryPerformanceFrequency
    InitializeSRWLock AcquireSRWLockExclusive AcquireSRWLockShared ReleaseSRWLockExclusive
    ReleaseSRWLockShared TryAcquireSRWLockExclusive TryAcquireSRWLockShared
    GetCurrentProcess GetCurrentProcessId GetProcessHandleCount K32GetProcessMemoryInfo Sleep)

ucrtbase_vcruntime=(memchr memcmp memcpy memmove strchr strrchr strstr wcschr wcsrchr wcsstr
    setjmp longjmp __intrinsic_setjmp __intrinsic_setjmpex __C_specific_handler _local_unwind)
dlls="ucrtbase kernel32 ws2_32 bcrypt crypt32 advapi32 user32 opengl32 gdi32 winmm shell32"
[ "$host" = linux ] || sysdir=$(cygpath -u "${SYSTEMROOT:-C:\\Windows}")/System32
for d in $dlls; do
    if [ "$host" = linux ]; then
        # What the SDK's import library for the DLL names. The UCRT's names
        # the API-set DLLs, every function of which ucrtbase.dll exports.
        named=
        case "$d" in
            ucrtbase) implib="$sdk/sdk/lib/ucrt/$arch/ucrt.lib" pattern='api-ms-win-crt-*.dll';;
            # The SDK imports Winsock's socket functions by ordinal; the
            # DLL exports each by name as well.
            ws2_32)   implib="$sdk/sdk/lib/um/$arch/$d.lib" pattern="$d.dll" named=--ordinals-named;;
            *)        implib="$sdk/sdk/lib/um/$arch/$d.lib" pattern="$d.dll";;
        esac
        python3 "$here/scripts/rt/winsdk.py" exports $named "$implib" "$pattern" > "$work/$d.raw"
        # An MSVC program takes these from vcruntime140.dll, which the bundle
        # does not use; ucrtbase.dll exports them too (they are in the
        # ucrtbase.def of every bundle built on Windows), but the SDK's
        # import library for the UCRT does not name them.
        [ "$d" != ucrtbase ] || printf '%s\n' "${ucrtbase_vcruntime[@]}" >> "$work/$d.raw"
        sort -u "$work/$d.raw" > "$work/$d.exports"
        continue
    fi
    # Exported names, forwarded ones included ("name (forwarded to ...)").
    dumpbin -nologo -exports "$(w "$sysdir/$d.dll")" | tr -d '\r' | awk '
        $1 ~ /^[0-9]+$/ && NF >= 3 {
            if ($4 ~ /^\(forwarded/ || NF == 3) print $3; else print $4
        }' | sort -u > "$work/$d.exports"
done
: > "$work/unresolved.txt"
for d in $dlls; do : > "$work/$d.syms"; done
while read -r sym; do
    found=
    for d in $dlls; do
        if grep -qxF "$sym" "$work/$d.exports"; then echo "$sym" >> "$work/$d.syms"; found=1; break; fi
    done
    [ -n "$found" ] || echo "$sym" >> "$work/unresolved.txt"
done < "$work/needed.txt"
# Programs can declare C functions that no runtime object calls. Ship the
# named UCRT exports as import stubs; lld extracts only referenced members.
grep -E '^[A-Za-z_][A-Za-z0-9_]*$' "$work/ucrtbase.exports" >> "$work/ucrtbase.syms"
sort -u -o "$work/ucrtbase.syms" "$work/ucrtbase.syms"
# The adapter list goes to kernel32 only, never to whichever DLL exports a
# name first: it must fail here if kernel32.dll lacks one.
: > "$work/adapter_missing.txt"
for sym in "${adapter_kernel32[@]}"; do
    if grep -qxF "$sym" "$work/kernel32.exports"; then echo "$sym" >> "$work/kernel32.syms"
    else echo "$sym" >> "$work/adapter_missing.txt"; fi
done
sort -u -o "$work/kernel32.syms" "$work/kernel32.syms"
if [ -s "$work/adapter_missing.txt" ]; then
    echo "build_windows_bundle.sh: kernel32.dll does not export these adapter functions:" >&2
    sed 's/^/  /' "$work/adapter_missing.txt" >&2
    exit 1
fi
if [ -s "$work/unresolved.txt" ]; then
    echo "build_windows_bundle.sh: no system DLL exports these symbols:" >&2
    sed 's/^/  /' "$work/unresolved.txt" >&2
    exit 1
fi
for d in $dlls; do
    [ -s "$work/$d.syms" ] || continue
    { echo "LIBRARY $d.dll"; echo "EXPORTS"; sed 's/^/    /' "$work/$d.syms"; } > "$dest/lib/$d.def"
    "$tc/bin/llvm-dlltool$exe" -m i386:x86-64 -d "$dest/lib/$d.def" -l "$dest/lib/$d.lib"
    echo "   $d.dll: $(wc -l < "$work/$d.syms") symbols"
done

cp "$builtins_src" "$dest/lib/clang_rt.builtins.lib"

# 4. Smoke test: link a program that calls into the runtime with only the
#    bundle (no SDK library path, no default libraries) and run it.
echo "== smoke test"
cat > "$work/smoke.c" <<'SMOKE'
#include "runtime/iron_runtime.h"
extern int toupper(int);
int main(int argc, char **argv) {
    int (*volatile upper)(int) = toupper;
    if (upper('a') != 'A') return 4;
    /* A _Thread_local with an initializer: the TLS template from the entry
     * object's _tls_used must reach every thread. */
    if (iron_stack_gen != IRON_STACK_GEN_INIT) return 3;
    iron_runtime_init(argc, argv);
    Iron_println(iron_string_from_literal("bundle ok", 9));
    return 0;
}
SMOKE
"$clang" --target="$triple" -O2 -std=gnu17 -nostdinc -isystem "$("$clang" -print-resource-dir)/include" \
    -I "$here/src" -I "$here/src/stdlib" -c "$work/smoke.c" -o "$work/smoke.obj"
libs=()
for d in $dlls; do [ -f "$dest/lib/$d.lib" ] && libs+=("$dest/lib/$d.lib"); done
"$tc/bin/lld-link$exe" -nologo -nodefaultlib -subsystem:console -entry:mainCRTStartup \
    "-out:$(w "$work/smoke.exe")" "$dest/lib/iron_crt0.obj" "$work/smoke.obj" "$dest/lib/iron_rt.lib" \
    "${libs[@]}" "$dest/lib/clang_rt.builtins.lib"
got=$(run_exe "$work/smoke.exe" | tr -d '\r')
[ "$got" = "bundle ok" ] || { echo "build_windows_bundle.sh: smoke test printed '$got'" >&2; exit 1; }

# A C adapter that calls every adapter_kernel32 function links with only the
# bundle and runs.
"$clang" --target="$triple" -O2 -std=gnu17 -ffreestanding -nostdinc \
    -isystem "$("$clang" -print-resource-dir)/include" \
    -c "$here/tests/windows/adapter_imports.c" -o "$work/adapter_imports.obj"
"$tc/bin/lld-link$exe" -nologo -nodefaultlib -subsystem:console -entry:mainCRTStartup \
    "-out:$(w "$work/adapter_imports.exe")" "$dest/lib/iron_crt0.obj" "$work/adapter_imports.obj" \
    "$dest/lib/iron_rt.lib" "${libs[@]}" "$dest/lib/clang_rt.builtins.lib"
run_exe "$work/adapter_imports.exe" || { echo "build_windows_bundle.sh: adapter import probe exited $?" >&2; exit 1; }

commit=${IRON_COMMIT:-$(cd "$here" && git rev-parse --short=8 HEAD 2>/dev/null || echo unknown)}
cat > "$dest/rt.txt" <<MANIFEST
iron-rt 2
version $version
commit $commit
target $target
triple $triple
libc ucrt
tls $tls_line
llvm $llvm
MANIFEST
if [ "$host" = linux ]; then
    echo "winsdk $(sed -n 's/^sdk //p' "$sdk/iron-winsdk.txt") crt $(sed -n 's/^crt //p' "$sdk/iron-winsdk.txt")" >> "$dest/rt.txt"
    # Wine keeps files open in the prefix until its server has gone.
    stop_wine
    rm -rf "$WINEPREFIX"
fi

# Neutral ownership: the archive is unpacked as root in containers and CI,
# where tar would otherwise try to restore Windows' uid and gid and fail.
( cd "$out" && tar --owner=0 --group=0 --numeric-owner -czf "$name.tar.gz" "$name" && \
  (sha256sum "$name.tar.gz" 2>/dev/null || shasum -a 256 "$name.tar.gz") > "$name.tar.gz.sha256" )
# Microsoft's SDK and CRT are never redistributed: no file of them may be in
# the archive, as a file or as an object inside a library.
if [ "$host" = linux ] && ! python3 "$here/scripts/rt/winsdk.py" check "$sdk" "$out/$name.tar.gz"; then
    rm -rf "$out/$name.tar.gz" "$out/$name.tar.gz.sha256" "$dest"
    exit 1
fi
echo "== wrote $out/$name.tar.gz"
cat "$out/$name.tar.gz.sha256"
