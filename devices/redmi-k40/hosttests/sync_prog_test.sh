#!/bin/bash
# Standalone host test of the working tree. No Mesa checkout or iOS SDK needed.
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Take the actual batch field and helpers from the added lines of the patch.
sed -n 's/^+//p' ../../../tools/mesa/metal/fd6-syncprog.patch > "$tmp/added"
sed -n '/^   unsigned hakios_prev_prog_words;$/p' "$tmp/added" > "$tmp/batch.inc"
awk '/^static unsigned$/ { copy=1 } copy { print } /^hakios_sync_prog_waits\(/ { lastfn=1 }
     lastfn && /^}$/ { exit }' "$tmp/added" > "$tmp/wait.inc"
sed -n '/^alioth_sync_prog_arg(/,/^}$/p' ../overlays/userland/src/alioth_metal.m > "$tmp/arg.inc"

nice -n 19 "${CXX:-c++}" -std=c++17 -pthread -Wall -Wextra -Werror -I"$tmp" sync_prog_test.cpp -o "$tmp/check"
# The limit is initialized once per process.
for value in threads unset 0 1 2 1024 65535 65536 0bad 1024bad +12 -2 ' 20' '2 ' 00 ''; do
	timeout 20 "$tmp/check" "$value"
done
echo "PASS sync_prog_test (boot arguments, thresholds, batches, threads, two-second windows)"
