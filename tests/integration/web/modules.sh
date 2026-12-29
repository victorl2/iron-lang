#!/usr/bin/env bash
# Check the import itself, even when nothing calls into the module. With
# emcc installed, require a successful link as well as the banner (#3415).
set -euo pipefail
ironc=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cp "$here/../../../.emsdk-version" .
"$ironc" check --target=web "$here/hello.iron"
if command -v emcc >/dev/null; then
    "$ironc" build --target=web "$here/hello.iron" >build.log || { cat build.log; exit 1; }
    grep -F 'using emcc' build.log
    test -s dist/web/index.wasm
    if command -v node >/dev/null; then
        node dist/web/index.js >out
        grep -Fx 6162 out
        grep -Fx YWI= out
    fi
else
    if "$ironc" build --target=web "$here/hello.iron" >build.log 2>&1; then exit 1; fi
    grep -F 'emcc not found in PATH' build.log
fi

for module in net http websocket mysql crypto ml compress regex; do
    printf 'import %s\nfunc main() {}\n' "$module" > app.iron
    for action in check build; do
        if [[ $action == build ]] && ! command -v emcc >/dev/null; then continue; fi
        if "$ironc" "$action" --target=web app.iron >log 2>&1; then
            echo "$action accepted import $module for web"
            exit 1
        fi
        grep -F "the $module module" log | grep -F web || { cat log; exit 1; }
        # The imports of websocket itself must not produce two more errors.
        if [[ $action == check ]]; then
            [[ $(grep -cF 'error[E0209]' log) == 1 ]] || { cat log; exit 1; }
        fi
    done
done
