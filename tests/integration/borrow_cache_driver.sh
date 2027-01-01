#!/usr/bin/env bash
# Count interpreter starts, independent of the speed of the machine (#1848).
set -eu
driver="$(dirname "$0")/borrow_cache_corpus.sh"
export PYTHON
PYTHON=$(command -v python3)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/python3" <<'WRAP'
#!/bin/sh
echo start >> "$0.starts"
exec "$PYTHON" "$@"
WRAP
cat > "$work/ironc" <<'FAKE'
#!/bin/sh
echo "$*" >> "$0.calls"
if [ "$4" = --no-borrow-cache ]; then
    echo '{"result": 1}'
else
    case "$FAULT" in
        missing) echo '{"result": 1}' ;;
        report) echo '{"cache": {}, "result": true}' ;;
        *) echo '{"cache": {"hits": 1}, "result": 1}' ;;
    esac
    case "$FAULT" in
        diagnostics) echo changed >&2 ;;
        status) exit 1 ;;
    esac
fi
FAKE
chmod +x "$work/python3" "$work/ironc"
export PATH="$work:$PATH"
for dir in compile_fail/borrow integration/borrow_{accept,stdlib,strict}; do
    mkdir -p "$work/$dir"
    touch "$work/$dir"/{1,2,3}.iron
done
FAULT= "$driver" "$work/ironc" "$work"
test "$(wc -l < "$work/ironc.calls")" -eq 63
test "$(wc -l < "$work/python3.starts")" -eq 1
for fault in report diagnostics status missing; do
    if FAULT="$fault" "$driver" "$work/ironc" "$work" > "$work/out" 2>&1; then exit 1; fi
    case "$fault" in
        missing) grep -q "no cache in use" "$work/out" ;;
        *) grep -q "cold differs" "$work/out" ;;
    esac
done
