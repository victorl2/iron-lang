#!/bin/bash
# other_steps.sh - runs a command with the steps of the json readers that the
# library does not use.
#
# JsonReader and JsonStream have their steps twice, in Iron (json.iron,
# JsonText) and in C (iron_json_reader.h, iron_json_stream.h), and both do the
# same. JSON_STEPS_IN_C chooses, a constant of json.iron: this makes a copy of
# the library with the other choice, and gives the compiler that copy.
#
# usage: tests/json/other_steps.sh COMMAND [ARGUMENT...]
set -u
source_dir=$(cd "$(dirname "$0")/../../src" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/iron_json_steps_XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir "$work/src"
for part in "$source_dir"/*; do
    [ "$(basename "$part")" = stdlib ] || ln -s "$part" "$work/src/"
done
cp -R "$source_dir/stdlib" "$work/src/stdlib"
choice='val JSON_STEPS_IN_C: Bool = '
case "$(grep "^$choice" "$source_dir/stdlib/json.iron")" in
    "${choice}true") other=false ;;
    "${choice}false") other=true ;;
    *) echo "other_steps: json.iron does not choose the steps"; exit 1 ;;
esac
sed "s/^$choice.*/$choice$other/" "$source_dir/stdlib/json.iron" > "$work/src/stdlib/json.iron"
IRON_LIB_DIR="$work/src" "$@"
