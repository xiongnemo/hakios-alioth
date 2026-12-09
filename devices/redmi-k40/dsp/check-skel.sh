#!/bin/bash
# Is a skel built here one the cDSP's user-process loader takes? (what lightforge-hvx found on a phone, and what
# Xiaomi's skels on this one look like): a Hexagon v66 shared object, PIC (no text relocations), a SysV hash table,
# every loadable segment on a 4 KB page in the file and in memory (the loader mprotect()s each), no stack protector,
# our entry point exported, and nothing imported that the unsigned shell does not export -- skel/shell-imports.txt
# (the names we take, each seen in the phone's fastrpc_shell_unsigned_3), or the shell itself when given.
# usage: bash check-skel.sh SKEL.so [fastrpc_shell_unsigned_3]
set -euo pipefail
skel=$1 shell=${2:-}
here=$(cd "$(dirname "$0")" && pwd)
RE=${READELF:-llvm-readelf-19}
fail=0
no() { echo "check-skel: $*"; fail=1; }

hdr=$($RE -h "$skel")
grep -q 'Type: *DYN' <<<"$hdr" || no "not a shared object"
grep -q 'Machine: *Qualcomm Hexagon' <<<"$hdr" || no "not Hexagon"
grep -qE 'Flags: *0x66' <<<"$hdr" || no "not v66 ($(grep Flags <<<"$hdr"))"
dyn=$($RE -d "$skel")
grep -q '(HASH)' <<<"$dyn" || no "no SysV hash table"
grep -q 'TEXTREL' <<<"$dyn" && no "text relocations"
grep -q '(NEEDED)' <<<"$dyn" && echo "check-skel: note: NEEDED $(grep NEEDED <<<"$dyn" | sed 's/.*\[//;s/\]//' | tr '\n' ' ')"
while read -r type off va pa fsz msz flg align; do
	[ "$type" = LOAD ] || continue
	(( (off & 0xfff) == 0 && (va & 0xfff) == 0 )) || no "segment at file $off / memory $va not on a 4 KB page"
	(( align == 0x1000 )) || no "segment alignment $align (want 0x1000)"
done < <($RE -lW "$skel" | awk '$1=="LOAD"{print $1, $2, $3, $4, $5, $6, $7, $NF}')
syms=$($RE --dyn-syms -W "$skel")
grep -qE 'FUNC +GLOBAL +DEFAULT +[0-9]+ hakios_hvx_skel_handle_invoke$' <<<"$syms" || no "hakios_hvx_skel_handle_invoke not exported"
imports=$(awk '$7=="UND" && NF>=8 {print $8}' <<<"$syms" | sed 's/@.*//' | sort -u)
grep -q __stack_chk <<<"$imports" && no "stack protector imports"
allowed=$(grep -v '^#' "$here/skel/shell-imports.txt" | sort -u)
extra=$(comm -23 <(echo "$imports") <(echo "$allowed") | grep . || true)
[ -z "$extra" ] || no "imports not in skel/shell-imports.txt: $(echo $extra)"
if [ -n "$shell" ]; then
	exports=$($RE --dyn-syms -W "$shell" | awk '$7!="UND" && NF>=8 {print $8}' | sed 's/@.*//' | sort -u)
	missing=$(comm -23 <(echo "$imports") <(echo "$exports") | grep . || true)
	[ -z "$missing" ] || no "imports the shell does not export: $(echo $missing)"
	echo "check-skel: against $(basename "$shell") ($(wc -l <<<"$exports") exports)"
fi
echo "check-skel: $(basename "$skel"): $(stat -c %s "$skel") bytes, imports: $(echo $imports)"
exports=$(awk '$7!="UND" && $7!="Ndx" && NF>=8 && $5!="LOCAL" && $4!="SECTION" {print $8}' <<<"$syms" | sort -u)
echo "check-skel: exports: $(echo $exports)"
exit $fail
