#!/bin/bash
# Break one of the kernel's files on purpose and see whether a test notices: a piece of text is replaced in a scratch
# copy of the file (the repository is not touched), the test is built against the copy and all its scenarios are run.
# A change no scenario notices is a scenario still to write -- or a line that does nothing.
#
#   bash devices/redmi-k40/hosttests/mutate.sh [--worktree | --rev REV] TEST FILE OLD NEW
#
#   TEST     psci_sleep_test, gic_v3_irq_test, umi_keys_test, cpufreq_sleep_test, battery_time_test, lowbatt_test, fpc_test, fpc_pulse_test
#   FILE     the file to break, under the overlay (devices/redmi-k40/overlays/xnu/files): osfmk/arm64/psci_smp.c ...
#   OLD NEW  the text to replace (its first occurrence) and what to put there
#
# Exit 0: a scenario failed (the change was caught; "caught by:" lists them); 1: every scenario passed (MISSED);
# 2: OLD is not in the file, or the change does not build. OLD and NEW the same: the test as it is (0: all pass).
# mutations.sh lists the breaks the tests were shown to catch; run.sh --mutations runs them all.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$HERE/lib.sh"
die() { echo "mutate.sh: $*" >&2; exit 2; }

what=HEAD
while [ $# -gt 0 ]; do
	case $1 in
	--worktree) what=worktree; shift ;;
	--rev) what=$2; shift 2 ;;
	*) break ;;
	esac
done
[ $# -eq 4 ] || die "usage: mutate.sh [--worktree | --rev REV] TEST FILE OLD NEW"
name=$1 file=$2 old=$3 new=$4

W=$(mktemp -d "${TMPDIR:-/tmp}/hosttests-mutate.XXXXXX")
trap 'rm -rf "$W"' EXIT
ht_sources "$W" "$what" "$name" || die "the sources could not be laid out"
[ -f "$W/src/$file" ] || die "$file is not among the files the tests compile ($HT_SOURCES)"
python3 - "$W/src/$file" "$old" "$new" <<'PYTHON' || die "\"$old\" is not in $file"
import sys
path, old, new = sys.argv[1:4]
text = open(path).read()
if old not in text:
    sys.exit(1)
open(path, 'w').write(text.replace(old, new, 1))
PYTHON
ht_stubs "$W"
ht_flags "$W"
if ! ht_build "$W" "$name"; then
	head -5 "$W/$name.errors" >&2
	die "the change does not build"
fi
list=$(ht_scenarios "$W" "$name")
[ -n "$list" ] || die "$name lists no scenario"
caught=
for scenario in $list; do
	ht_run "$W" "$name" "$scenario" || caught="$caught $scenario"
done
if [ "$old" = "$new" ]; then
	[ -z "$caught" ] || { echo "failed as it is:$caught"; exit 1; }
	echo "every scenario of $name passes"
	exit 0
fi
if [ -n "$caught" ]; then
	echo "caught by:$caught"
	exit 0
fi
echo "MISSED: every scenario of $name passes with the change"
exit 1
