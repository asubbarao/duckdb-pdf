#!/bin/bash
# Compiles the switchable copies of src/ and links them into build/mutants/unittest. Needs `make release` with
# GEN=ninja. Linux only. See test/GARDENING.md.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=$root/build/mutants
mkdir -p "$out/obj"
python3 "$here/mutate.py" "$root/src" "$out/src" "$out/map.tsv"
cd "$root/build/release"
ninja -t compdb | python3 -c '
import json, sys
root, out = sys.argv[1:]
for c in json.load(sys.stdin):
    folder, _, name = c["file"].rpartition("/")
    if folder == root + "/src" and "pdf_extension.dir" in c["output"]:
        print(c["command"].replace(c["output"], f"{out}/obj/{name}.o")
              .replace(" -c " + c["file"], f" -I{root}/src -c {out}/src/{name}"))' "$root" "$out" |
	xargs -d '\n' -P "$(nproc)" -n 1 bash -c
lib=extension/pdf/libpdf_extension.a
cp $lib "$out/"
ar d "$out/libpdf_extension.a" $(ls "$out/obj" | grep '\.o$')
ar q "$out/libpdf_extension.a" "$out"/obj/*.o
link() { ninja -t commands "$1" | tail -1 | sed "$2" | bash; }
link src/libduckdb.so "s#$lib#$out/libpdf_extension.a#g; s#-o src/libduckdb.so#-o $out/libduckdb.so#"
link test/unittest "s# src/libduckdb.so # $out/libduckdb.so #g; s#-Wl,-rpath,[^ ]*#-Wl,-rpath,$out#; s#-o test/unittest#-o $out/unittest#"
