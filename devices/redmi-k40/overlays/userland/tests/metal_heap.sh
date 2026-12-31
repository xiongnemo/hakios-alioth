#!/bin/sh
set -eu
cd "$(dirname "$0")"
grep -q 'hmHeapSnapshotV1:.*length:.*options:' ../src/alioth_metal.m || {
	echo 'FAIL: Metal device does not implement heap inspection' >&2
	exit 1
}
exe=$(mktemp)
trap 'rm -f "$exe"' EXIT
for cc in gcc clang; do
	"$cc" -std=c11 -O2 -Wall -Wextra -Werror -pthread metal_heap.c -o "$exe"
	for test in clean before after late double zone; do
		timeout 20 "$exe" "$test"
		echo "$cc $test passed"
	done
done
