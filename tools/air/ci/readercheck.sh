#!/bin/bash
# Upstream's reader check (github.com/oosexgang/hakios-xnu-kernel, branch common, e6585602:
# components/metal/tools/air/readercheck.c) against OUR bitcode reader (tools/mesa/metal/air: air_bitcode.c,
# air_module.c, air_layout.c, air_metallib.c + Mesa's ralloc.c), under ASan + UBSan, every allocation over 256 MB an
# error. Good modules: upstream's plug-in fixtures (plugin/tests/fixtures/*_bc.hpp) at that commit; the "-- BASE"
# modules: plugin/tools/kernels/*.ll through this machine's llvm-as (upstream's byte changes were made against
# llvm-as 18; a base whose bytes differ is skipped). The upstream files are fetched for the run (a partial clone:
# only the blobs read). Exit status: readercheck's.
# usage: readercheck.sh OUT.txt        (env.sh: MC_MESA's patched source for the Mesa headers)
set -uo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
OUT=${1:?usage: readercheck.sh OUT.txt}
AIR=$MC_ROOT/tools/mesa/metal/air
UP=e6585602c5c8297cc8401761bde23f9fa8231f88
MESA_SRC=$MC_MESA/src
U=$MC_WORK/upstream-hxk
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
if ! git -C "$U" cat-file -e "$UP^{commit}" 2> /dev/null; then
	rm -rf "$U"
	git init -q "$U"
	git -C "$U" remote add origin https://github.com/oosexgang/hakios-xnu-kernel.git
	git -C "$U" config remote.origin.promisor true
	git -C "$U" config remote.origin.partialclonefilter blob:none
	git -C "$U" fetch -q --depth 1 --filter=blob:none origin $UP || { echo "readercheck.sh: upstream fetch failed"; exit 1; }
fi
mkdir "$WORK/good" "$WORK/kernels" "$WORK/fix" "$WORK/ll"
git -C "$U" show $UP:components/metal/tools/air/readercheck.c > "$WORK/readercheck.c"
for f in $(git -C "$U" ls-tree --name-only $UP components/metal/plugin/tests/fixtures/ | grep '_bc\.hpp$'); do
	git -C "$U" show "$UP:$f" > "$WORK/fix/$(basename "$f")"
done
for f in $(git -C "$U" ls-tree --name-only $UP components/metal/plugin/tools/kernels/ | grep '\.ll$'); do
	git -C "$U" show "$UP:$f" > "$WORK/ll/$(basename "$f")"
done
python3 -I - "$WORK/fix" "$WORK/good" <<'EOF'
import pathlib, re, sys
for h in sorted(pathlib.Path(sys.argv[1]).glob('*_bc.hpp')):
    body = h.read_text().split('[] = {', 1)[1].split('};', 1)[0]
    data = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', body))
    (pathlib.Path(sys.argv[2]) / (h.name[:-len('_bc.hpp')] + '.bc')).write_bytes(data)
EOF
shopt -s nullglob
for ll in "$WORK"/ll/*.ll; do
	llvm-as -o "$WORK/kernels/$(basename "$ll" .ll).bc" "$ll" 2> /dev/null || true
done
{
	echo "readercheck (upstream ${UP:0:8}) against $(git -C "$MC_ROOT" rev-parse --short HEAD):tools/mesa/metal/air;" \
	     "llvm-as $(llvm-as --version | grep -o 'version [0-9.]*' | head -1)"
	echo "good modules: $(ls "$WORK"/good/*.bc | wc -l); llvm-as bases: $(ls "$WORK"/kernels/*.bc | wc -l)"
} > "$OUT"
CFLAGS="-std=gnu11 -g -O1 -Wall -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
	-D_GNU_SOURCE -DHAVE_ENDIAN_H -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DHAVE_SECURE_GETENV"
export ASAN_OPTIONS=allocator_may_return_null=0:malloc_limit_mb=256:detect_leaks=1
# shellcheck disable=SC2086
cc $CFLAGS -I"$AIR" -I"$MESA_SRC/src" -I"$MESA_SRC/include" -o "$WORK/readercheck" \
	"$WORK/readercheck.c" "$AIR"/air_bitcode.c "$AIR"/air_module.c "$AIR"/air_layout.c "$AIR"/air_metallib.c \
	"$MESA_SRC/src/util/ralloc.c" 2> "$WORK/cc.err"
rc=$?
grep -E 'warning|error' "$WORK/cc.err" | grep -v readercheck.c | head -20 >> "$OUT"
[ $rc = 0 ] || { echo "readercheck: BUILD FAILED" >> "$OUT"; head -30 "$WORK/cc.err" >> "$OUT"; cat "$OUT"; exit 1; }
"$WORK/readercheck" "$WORK"/good/*.bc -- "$WORK"/kernels/*.bc > "$WORK/out" 2>&1
rc=$?
grep -v '^refused  \|^read     ' "$WORK/out" | head -40 >> "$OUT"
grep -E '^(read|refused)  ' "$WORK/out" | grep -E 'good modules|changed modules' >> "$OUT" || true
grep -c '^refused  ' "$WORK/out" | sed 's/$/ inputs refused/' >> "$OUT"
echo "readercheck exit $rc" >> "$OUT"
tail -4 "$OUT"
exit $rc
