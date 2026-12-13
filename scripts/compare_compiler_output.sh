#!/bin/bash
# Usage: compare_compiler_output.sh OLD_ROOT NEW_ROOT CORPUS_ROOT OUT_DIR [jobs]
# Runs both compilers over every .iron file under CORPUS_ROOT/tests and
# CORPUS_ROOT/examples with nothing set and compares: the output and exit
# status of `check`, and, where the old compiler accepts the file, the C
# that `build --emit-c` writes.
OLD=$1; NEW=$2; CORPUS=$3; OUT=$4; JOBS=${5:-8}
# OLD_LIB / NEW_LIB: the standard library each compiler reads (default: its own).
# NORMALISE=1: ignore the path and line of standard-library sites in the C.
# CHECK_FLAGS: flags given to both `check` runs (--borrow-check=on); the C
# is then not compared, since `build` is run with nothing set.
OLD_LIB=${OLD_LIB:-$OLD/src}; NEW_LIB=${NEW_LIB:-$NEW/src}; NORMALISE=${NORMALISE:-0}; CHECK_FLAGS=${CHECK_FLAGS:-}
mkdir -p "$OUT"; rm -f "$OUT"/res.*
one() {
    f=$1; id=$(echo "$f" | md5sum | cut -c1-12)
    w=$(mktemp -d); mkdir "$w/o" "$w/n"
    (cd "$w/o" && IRON_LIB_DIR=$OLD_LIB timeout 60 $OLD/build-bc/ironc check $CHECK_FLAGS "$f" > chk 2>&1; echo "rc=$?" >> chk)
    (cd "$w/n" && IRON_LIB_DIR=$NEW_LIB timeout 60 $NEW/build-bc/ironc check $CHECK_FLAGS "$f" > chk 2>&1; echo "rc=$?" >> chk)
    if ! cmp -s "$w/o/chk" "$w/n/chk"; then
        echo "CHECK-DIFF $f"; mkdir -p "$OUT/diff/$id"; cp "$w/o/chk" "$OUT/diff/$id/old.chk"; cp "$w/n/chk" "$OUT/diff/$id/new.chk"; echo "$f" > "$OUT/diff/$id/name"
    elif [ -n "$CHECK_FLAGS" ]; then
        echo "SAME-CHECK $f"
    elif grep -q '^rc=0$' "$w/o/chk"; then
        (cd "$w/o" && IRON_LIB_DIR=$OLD_LIB timeout 120 $OLD/build-bc/ironc build --emit-c "$f" > emit 2>&1; echo "rc=$?" >> emit)
        (cd "$w/n" && IRON_LIB_DIR=$NEW_LIB timeout 120 $NEW/build-bc/ironc build --emit-c "$f" > emit 2>&1; echo "rc=$?" >> emit)
        norm() { if [ "$NORMALISE" = 1 ]; then sed -E 's#"[^"]*/src/stdlib/([A-Za-z0-9_/]+\.iron)", [0-9]+#"stdlib/\1"#g; s#[^" ]*/src/stdlib/#stdlib/#g'; else cat; fi; }
        co=$(find "$w/o" -name '*.c' | sort | xargs cat 2>/dev/null | norm | md5sum | cut -c1-32)
        cn=$(find "$w/n" -name '*.c' | sort | xargs cat 2>/dev/null | norm | md5sum | cut -c1-32)
        nc=$(find "$w/o" -name '*.c' | wc -l)
        if ! cmp -s "$w/o/emit" "$w/n/emit"; then echo "EMIT-OUTPUT-DIFF $f"
        elif [ "$co" != "$cn" ]; then
            echo "C-DIFF $f"; mkdir -p "$OUT/diff/$id"; echo "$f" > "$OUT/diff/$id/name"
            find "$w/o" -name '*.c' | head -1 | xargs -I{} cp {} "$OUT/diff/$id/old.c"; find "$w/n" -name '*.c' | head -1 | xargs -I{} cp {} "$OUT/diff/$id/new.c"
        elif [ "$nc" = 0 ]; then echo "SAME-NO-C $f"
        else echo "SAME-C $f"; fi
    else
        echo "SAME-REJECTED $f"
    fi
    rm -rf "$w"
}
export -f one; export OLD NEW OUT OLD_LIB NEW_LIB NORMALISE CHECK_FLAGS
find "$CORPUS/tests" "$CORPUS/examples" -name '*.iron' | sort > "$OUT/files"
xargs -a "$OUT/files" -P "$JOBS" -I{} bash -c 'one "$@"' _ {} > "$OUT/results" 2>&1
cut -d' ' -f1 "$OUT/results" | sort | uniq -c
