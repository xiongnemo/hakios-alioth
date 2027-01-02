#!/bin/bash
# The host tests of our kernel files (README.md beside this): each test is built against the fake kernel and each of
# its scenarios run in a process of its own; PASS or FAIL a scenario, a summary, exit 1 on any failure (or a test that
# does not build).
#
#   bash devices/redmi-k40/hosttests/run.sh [--worktree | --rev REV] [--mutations] [TEST ...]
#
#   (default)    the kernel's files as committed (HEAD): edits in progress in the working tree cannot break the run
#   --worktree   the files as they are in the working tree (a change checked before it is committed)
#   --rev REV    as committed at REV
#   --mutations  instead of the tests: every deliberate break of mutations.sh, each of which a test must catch
#   TEST         only these (psci_sleep_test gic_v3_irq_test umi_keys_test cpufreq_sleep_test battery_time_test
#                fb_compose_test lowbatt_test fpc_test fpc_pulse_test gpu_llc_test)
#
# CC / CXX choose the compilers (cc, c++); HOSTTESTS_LOG=1 prints the kernel's log after a failed scenario.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$HERE/lib.sh"

what=HEAD
mutations=
tests=()
while [ $# -gt 0 ]; do
	case $1 in
	--worktree) what=worktree ;;
	--rev) what=$2; shift ;;
	--mutations) mutations=1 ;;
	-h|--help) sed -n '2,15p' "$0"; exit 0 ;;
	-*) echo "run.sh: unknown option $1" >&2; exit 2 ;;
	*) tests+=("$1") ;;
	esac
	shift
done
[ ${#tests[@]} -gt 0 ] || read -r -a tests <<< "$HT_TESTS"

if [ -n "$mutations" ]; then
	caught=0 missed=0 broken=0
	export HOSTTESTS_SECONDS=${HOSTTESTS_SECONDS:-20}       # (a break that makes the code hang is caught by the limit)
	if [ "$what" = worktree ]; then source_arg=(--worktree); else source_arg=(--rev "$what"); fi
	m() {
		local test=$1 file=$2 old=$3 new=$4 why=$5 out status
		case " ${tests[*]} " in *" $test "*) ;; *) return ;; esac
		out=$(bash "$HERE/mutate.sh" "${source_arg[@]}" "$test" "$file" "$old" "$new" 2>&1)
		status=$?
		case $status in
		0) caught=$((caught + 1)); echo "CAUGHT  $test: $why (${out##*caught by:})" ;;
		1) missed=$((missed + 1)); echo "MISSED  $test: $why"; echo "        $file: '$old' -> '$new'" ;;
		*) broken=$((broken + 1)); echo "BROKEN  $test: $why: $out" ;;
		esac
	}
	. "$HERE/mutations.sh"
	echo "hosttests mutations: $caught caught, $missed missed, $broken did not apply or build"
	[ $missed -eq 0 ] && [ $broken -eq 0 ]
	exit
fi

B=$(mktemp -d "${TMPDIR:-/tmp}/hosttests.XXXXXX")
trap 'rm -rf "$B"' EXIT
ht_sources "$B" "$what" "${tests[*]}" || exit 1
ht_stubs "$B"
ht_flags "$B"
if [ "$what" = worktree ]; then
	from="the working tree"
else
	from="$what $(git -C "$HT_ROOT" rev-parse --short "$what" 2> /dev/null)"
fi
echo "hosttests: the kernel's files from $from; sanitizers: ${HT_SAN[*]:-none}"

passed=0 failed=0
for test in "${tests[@]}"; do
	if [ ! -f "$HERE/$test.c" ] && [ ! -f "$HERE/$test.cpp" ]; then
		echo "FAIL $test: no such test"
		failed=$((failed + 1))
		continue
	fi
	if ! ht_build "$B" "$test"; then
		echo "FAIL $test: does not build"
		sed 's/^/    /' "$B/$test.errors" | head -30
		failed=$((failed + 1))
		continue
	fi
	scenarios=$(ht_scenarios "$B" "$test")
	if [ -z "$scenarios" ]; then
		echo "FAIL $test: lists no scenario"
		failed=$((failed + 1))
		continue
	fi
	for scenario in $scenarios; do
		if ht_run "$B" "$test" "$scenario"; then
			echo "PASS $test/$scenario"
			passed=$((passed + 1))
		else
			echo "FAIL $test/$scenario"
			sed 's/^/    /' "$B/said" | head -40
			failed=$((failed + 1))
		fi
	done
done
echo "hosttests: $passed passed, $failed failed"
[ $failed -eq 0 ]
