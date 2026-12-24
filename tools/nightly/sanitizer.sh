#!/usr/bin/env bash
# tools/nightly/sanitizer.sh [--bin <binary>] <store> <threads|memory>
#
# A nightly sanitizer pass (docs/details/TESTING.md, "The nightly suite"):
# every suite of the test suite, in one process, one after another, under
#   threads  ThreadSanitizer (build/tests-tsan), with address randomization off
#            (setarch -R: the sanitizer maps its shadow memory at fixed
#            addresses); a data race between our threads fails the pass
#            (tools/nightly/tsan.supp);
#   memory   AddressSanitizer and UndefinedBehaviorSanitizer
#            (build/tests-asan); a use after free, an overflow, a leak or
#            undefined behaviour fails the pass (tools/nightly/asan.supp names
#            what is kept on purpose).
# The vendored libraries are not instrumented.
#
# It appends one JSON line to <store>/history/<kind>.jsonl (the time, the
# commit, pass or fail, and how long it took), and on a failure puts the
# sanitizer's report and the failing suite's name under
# <store>/findings/<kind>/ and nowhere else. It prints only the commit and
# the duration, the same whether it passed or not, and exits 0 either way;
# non-zero only when it could not run.
#
# --bin replaces the binary with one of the caller's (the test's stand-in), which
# is then run as it is.
#
# Needs: build/tests-tsan or build/tests-asan (make test-nightly builds the one it runs), setarch, git, jq.
# Run by: make test-nightly (SHARD=threads and SHARD=memory).
set -uo pipefail
standin=""
if [ "${1:-}" = --bin ]; then standin=${2:?--bin takes a binary}; shift 2; fi
usage="usage: tools/nightly/sanitizer.sh [--bin <binary>] <store> <threads|memory>"
store=${1:?$usage}
kind=${2:?$usage}
cd "$(dirname "$0")/../.."
case "$kind" in
    threads) def=build/tests-tsan
             export TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1 suppressions=$PWD/tools/nightly/tsan.supp" ;;
    memory)  def=build/tests-asan
             export ASAN_OPTIONS="detect_leaks=1 halt_on_error=1 abort_on_error=0 detect_stack_use_after_return=1"
             export LSAN_OPTIONS="suppressions=$PWD/tools/nightly/asan.supp print_suppressions=0"
             export UBSAN_OPTIONS="halt_on_error=1 print_stacktrace=1" ;;
    *)       echo "sanitizer.sh: $kind is not threads or memory" >&2; exit 2 ;;
esac
bin=${standin:-$def}
[ -x "$bin" ] || { echo "sanitizer.sh: $bin is missing (make test-nightly builds it)" >&2; exit 2; }
findings="$store/findings/$kind"
mkdir -p "$findings" "$store/history" || exit 2
run() {
    if command -v setarch > /dev/null 2>&1 && [ -z "$standin" ]; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}
out=$(mktemp) || exit 2
trap 'rm -f "$out"' EXIT
start=$(date +%s)
rc=0
run "$bin" > "$out" 2>&1 || rc=$?
took=$(( $(date +%s) - start ))
result=pass
if [ "$rc" != 0 ]; then
    result=fail
    cp "$out" "$findings/report.txt"
    # The suite that was running: the last suite header the binary printed.
    sed -n 's/^== //p' "$out" | tail -n 1 > "$findings/suite.txt" || true
fi
commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)
# One line, its keys in order and a space after each colon and comma, as every
# line before it in the history is.
jq -rn --arg commit "$commit" --arg harness "$kind" --arg result "$result" --argjson seconds "$took" \
    '"{\"commit\": \($commit | tojson), \"harness\": \($harness | tojson), \"result\": \($result | tojson), "
     + "\"seconds\": \($seconds), \"time\": \(now | floor)}"' \
    >> "$store/history/$kind.jsonl" || exit 2
echo "$kind: commit $commit, ${took}s"
exit 0
