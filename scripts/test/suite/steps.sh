#!/usr/bin/env bash
# scripts/test/suite/steps.sh: make test's step timer (scripts/test/lib/step.sh)
# records each step and passes its exit status on, and the report lists every
# step, slowest first, with the build's share and the total.
#
# Run by: scripts/test/suite/source.sh.
. "$(dirname "$0")/../lib/common.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
step=scripts/test/lib/step.sh
export OC_STEP_TIMES="$tmp/times"
OC_STEP_T0=$(( $(date +%s%N) / 1000000 - 5000 ))          # five seconds ago
export OC_STEP_T0

out=$("$step" quick true) || fail "a step that succeeds is not reported as one"
grep -q '^step quick: [0-9]*\.[0-9]s$' <<<"$out" || fail "a step does not print its time: $out"
rc=0
"$step" slow bash -c 'exit 3' >/dev/null || rc=$?
[ "$rc" -eq 3 ] || fail "a step does not pass its command's exit status on"
grep -q '^quick [0-9]*$' "$OC_STEP_TIMES" && grep -q '^slow [0-9]*$' "$OC_STEP_TIMES" ||
    fail "the steps are not recorded"
echo "slow 4000" >> "$OC_STEP_TIMES"
report=$("$step" --report)
[ "$(sed -n 2p <<<"$report" | awk '{print $2}')" = slow ] || fail "the slowest step is not first: $report"
grep -q 'the build$' <<<"$report" || fail "the report has no build share: $report"
grep -q 's in all$' <<<"$report" || fail "the report has no total: $report"
ok "each step's time recorded and printed, its exit status kept; the report slowest first, with the build and the total"
