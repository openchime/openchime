#!/usr/bin/env bash
# scripts/nightly/fuzz.sh <harness> <store> [dictionary]
#
# One harness's night of fuzzing (docs/details/TESTING.md, "The nightly suite"):
#
#   1. replays the checked-in corpus and crash inputs
#      (tests/fuzz/corpus/<harness>/, tests/fuzz/crashes/<harness>/) through
#      the harness once (-runs=0), so a fixed crash that came back is found;
#   2. fuzzes for NIGHTLY_FUZZ_SECONDS (default 3600) from the store's grown
#      corpus and the checked-in one, with the dictionary, on every core
#      (-fork), a random seed, and on past a crash, a timeout or running out of
#      memory, so the run lasts as long whether it finds something or not;
#   3. minimises the grown corpus back into <store>/corpus/<harness>/
#      (-merge=1), so tomorrow starts where today stopped;
#   4. appends one JSON line to <store>/history/<harness>.jsonl: the time, the
#      commit, the harness, the seed, the inputs run, the coverage (cov, ft)
#      and the corpus size.
#
# Every crash, timeout or out-of-memory input, a replay failure, and the
# sanitizer's reports go to <store>/findings/<harness>/ and nowhere else: what
# it prints is the history line's fields alone, the same whether or not it
# found something, because a public repository's logs are public. It exits 0
# either way, and non-zero only when it could not run.
#
# NIGHTLY_HARNESS_BIN replaces build/fuzz/<harness> (the test's stand-in).
#
# Needs: build/fuzz/<harness> (make build-nightly), setarch, git, python3.
# Run by: make test-nightly HARNESS=<harness>.
# Tested by: scripts/test/suite/nightly.sh.
set -uo pipefail
h=${1:?usage: scripts/nightly/fuzz.sh <harness> <store> [dictionary]}
store=${2:?usage: scripts/nightly/fuzz.sh <harness> <store> [dictionary]}
dict=${3:-}
cd "$(dirname "$0")/../.."
bin=${NIGHTLY_HARNESS_BIN:-build/fuzz/$h}
seconds=${NIGHTLY_FUZZ_SECONDS:-3600}
[ -x "$bin" ] || { echo "fuzz.sh: $bin is missing (make build-nightly)" >&2; exit 2; }

findings="$store/findings/$h"
grown="$store/corpus/$h"
mkdir -p "$findings" "$grown" "$store/history" || exit 2
work=$(mktemp -d) || exit 2
trap 'rm -rf "$work"' EXIT
log="$findings/run.log"   # the harness's own words: findings only, never printed

# The machine runs the harness as its own: address randomization off, so a
# report's frames read the same every night.
run() {
    if command -v setarch > /dev/null 2>&1 && [ -z "${NIGHTLY_HARNESS_BIN:-}" ]; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

# 1. The replay.
replay=()
[ -d "tests/fuzz/corpus/$h" ] && replay+=("tests/fuzz/corpus/$h")
[ -d "tests/fuzz/crashes/$h" ] && replay+=("tests/fuzz/crashes/$h")
if [ "${#replay[@]}" -gt 0 ]; then
    run "$bin" -runs=0 -artifact_prefix="$findings/replay-" "${replay[@]}" >> "$log" 2>&1 || true
fi

# 2. The fuzzing.
seed=$(( $(od -An -N4 -tu4 /dev/urandom | tr -d ' ') % 2147483647 + 1 ))
cores=$(nproc 2>/dev/null || echo 1)
fresh="$work/fresh"
mkdir -p "$fresh"
inputs=("$grown")
[ -d "tests/fuzz/corpus/$h" ] && inputs+=("tests/fuzz/corpus/$h")
run "$bin" -fork="$cores" -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1 \
    -max_total_time="$seconds" -seed="$seed" ${dict:+-dict="$dict"} \
    -artifact_prefix="$findings/" "$fresh" "${inputs[@]}" > "$work/fuzz.log" 2>&1 || true
cat "$work/fuzz.log" >> "$log"

# 3. The corpus, minimised into the store's.
merged="$work/merged"
mkdir -p "$merged"
run "$bin" -merge=1 "$merged" "$grown" "$fresh" >> "$log" 2>&1 || true
if [ -n "$(ls -A "$merged" 2>/dev/null)" ]; then
    rm -rf "$grown" && mv "$merged" "$grown"
fi

# 4. The record: the last progress line's counts.
read -r runs cov ft < <(python3 -I - "$work/fuzz.log" <<'PY'
import re, sys
runs = cov = ft = 0
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"#(\d+)\b.*?\bcov: (\d+) ft: (\d+)", line)
    if m:
        runs, cov, ft = map(int, m.groups())
print(runs, cov, ft)
PY
) || { runs=0; cov=0; ft=0; }
corpus=$(find "$grown" -type f | wc -l)
commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)
line=$(python3 -I -c 'import json, sys, time
print(json.dumps({"time": int(time.time()), "commit": sys.argv[1], "harness": sys.argv[2],
                  "seed": int(sys.argv[3]), "runs": int(sys.argv[4]), "cov": int(sys.argv[5]),
                  "ft": int(sys.argv[6]), "corpus": int(sys.argv[7])}, sort_keys=True))' \
    "$commit" "$h" "$seed" "$runs" "$cov" "$ft" "$corpus") || exit 2
echo "$line" >> "$store/history/$h.jsonl"
echo "$line"
exit 0
