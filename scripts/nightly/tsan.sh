#!/usr/bin/env bash
# scripts/nightly/tsan.sh <store>
#
# The nightly ThreadSanitizer pass (docs/details/TESTING.md, "The nightly
# suite"): every suite SUITES[] marks as starting threads (tests/main.c,
# `--list threads`: THREADS, TIMED and WALK) under ThreadSanitizer, in one
# process, one after another, with address randomization off (setarch -R:
# the sanitizer maps its shadow memory at fixed addresses). A data race
# between our threads fails the pass (tests/tsan.supp); the vendored
# libraries are not instrumented.
#
# It appends one JSON line to <store>/history/threads.jsonl (the time, the
# commit, pass or fail, and how long it took), and on a failure puts the
# sanitizer's report and the failing suite's name under
# <store>/findings/threads/ and nowhere else. It prints only the commit and
# the duration, the same whether it passed or not, and exits 0 either way;
# non-zero only when it could not run.
#
# NIGHTLY_TSAN_BIN replaces build/tests-tsan (the test's stand-in).
#
# Needs: build/tests-tsan (make build-nightly), setarch, git, python3.
# Run by: make test-nightly PART=threads.
# Tested by: scripts/test/suite/nightly.sh.
set -uo pipefail
store=${1:?usage: scripts/nightly/tsan.sh <store>}
cd "$(dirname "$0")/../.."
bin=${NIGHTLY_TSAN_BIN:-build/tests-tsan}
[ -x "$bin" ] || { echo "tsan.sh: $bin is missing (make build-nightly)" >&2; exit 2; }
findings="$store/findings/threads"
mkdir -p "$findings" "$store/history" || exit 2
run() {
    if command -v setarch > /dev/null 2>&1 && [ -z "${NIGHTLY_TSAN_BIN:-}" ]; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}
list=$(run "$bin" --list threads) || { echo "tsan.sh: $bin --list threads failed" >&2; exit 2; }
export OC_TEST_ONLY OC_TEST_JOBS=1
OC_TEST_ONLY=$(tr '\n' ',' <<<"$list" | sed 's/,$//')
export TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1 suppressions=$PWD/tests/tsan.supp"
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
    grep -oE '^test_[a-z0-9_]+' "$out" | tail -n 1 > "$findings/suite.txt" || true
fi
commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)
python3 -I -c 'import json, sys, time
print(json.dumps({"time": int(time.time()), "commit": sys.argv[1], "harness": "threads",
                  "result": sys.argv[2], "seconds": int(sys.argv[3])}, sort_keys=True))' \
    "$commit" "$result" "$took" >> "$store/history/threads.jsonl" || exit 2
echo "threads: commit $commit, ${took}s"
exit 0
