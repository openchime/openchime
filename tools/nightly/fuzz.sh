#!/usr/bin/env bash
# tools/nightly/fuzz.sh [--bin <binary>] [--shared] <harness> <store> <seconds> <folder> [dictionary]
#
# One harness's night of fuzzing (docs/details/TESTING.md, "The nightly suite"):
#
#   1. replays the checked-in crash inputs (crashes/<harness>/ beside the harness,
#      <folder>: tests/fuzzing/ or a self-contained library's tests/fuzzing/)
#      through the harness once (-runs=0), so a fixed crash that came back is
#      found;
#   2. fuzzes for <seconds> from the store's grown corpus -- seeded by
#      build/fuzz-seeds when it is empty -- with the dictionary, on every core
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
# --bin replaces build/fuzz/<harness> with a binary of the caller's (the test's
# stand-in), which is then run as it is. --shared fuzzes on one core
# (-fork=1), for a run of every harness at once on one machine
# (`make test-nightly` with no SHARD), where each would otherwise take them all.
#
# Needs: build/fuzz/<harness> and build/fuzz-seeds (make build), setarch, git, jq.
# Run by: make test-nightly.
set -uo pipefail
standin=""
if [ "${1:-}" = --bin ]; then standin=${2:?--bin takes a binary}; shift 2; fi
shared=""
if [ "${1:-}" = --shared ]; then shared=1; shift; fi
usage="usage: tools/nightly/fuzz.sh [--bin <binary>] [--shared] <harness> <store> <seconds> <folder> [dictionary]"
h=${1:?$usage}
store=${2:?$usage}
seconds=${3:?$usage}
fdir=${4:?$usage}   # the harness's folder (tools/make/tests.mk)
dict=${5:-}
cd "$(dirname "$0")/../.."
bin=${standin:-build/fuzz/$h}
[ -x "$bin" ] || { echo "fuzz.sh: $bin is missing (make build)" >&2; exit 2; }

findings="$store/findings/$h"
grown="$store/corpus/$h"
mkdir -p "$findings" "$grown" "$store/history" || exit 2
work=$(mktemp -d) || exit 2
trap 'rm -rf "$work"' EXIT
log="$findings/run.log"   # the harness's own words: findings only, never printed

# The machine runs the harness as its own: address randomization off, so a
# report's frames read the same every night.
run() {
    if command -v setarch > /dev/null 2>&1 && [ -z "$standin" ]; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

# 1. The replay.
replay=()
[ -d "$fdir/crashes/$h" ] && replay+=("$fdir/crashes/$h")
if [ "${#replay[@]}" -gt 0 ]; then
    run "$bin" -runs=0 -artifact_prefix="$findings/replay-" "${replay[@]}" >> "$log" 2>&1 || true
fi

# 2. The fuzzing.
seed=$(( $(od -An -N4 -tu4 /dev/urandom | tr -d ' ') % 2147483647 + 1 ))
cores=$(nproc 2>/dev/null || echo 1)
[ -n "$shared" ] && cores=1
fresh="$work/fresh"
mkdir -p "$fresh"
inputs=("$grown")
if [ -z "$(ls -A "$grown" 2>/dev/null)" ] && [ -x build/fuzz-seeds ]; then
    build/fuzz-seeds "$work/seeds" > /dev/null 2>&1 || true
    [ -d "$work/seeds/$h" ] && inputs+=("$work/seeds/$h")
fi
run "$bin" -fork="$cores" -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1 \
    -max_total_time="$seconds" -seed="$seed" ${dict:+-dict="$dict"} \
    -artifact_prefix="$findings/" "$fresh" "${inputs[@]}" > "$work/fuzz.log" 2>&1 || true
cat "$work/fuzz.log" >> "$log"

# 3. The corpus, minimised into the store's.
merged="$work/merged"
mkdir -p "$merged"
run "$bin" -merge=1 "$merged" "${inputs[@]}" "$fresh" >> "$log" 2>&1 || true
if [ -n "$(ls -A "$merged" 2>/dev/null)" ]; then
    rm -rf "$grown" && mv "$merged" "$grown"
fi

# 4. The record: the last progress line's counts.
read -r runs cov ft < <(LC_ALL=C awk '
    /^#[0-9]+([^0-9A-Za-z_]|$)/ && match($0, /[^0-9A-Za-z_]cov: [0-9]+ ft: [0-9]+/) {
        split(substr($0, RSTART + 1, RLENGTH - 1), f, " ")
        match($0, /^#[0-9]+/)
        runs = substr($0, 2, RLENGTH - 1); cov = f[2]; ft = f[4]
    }
    END { print runs + 0, cov + 0, ft + 0 }' "$work/fuzz.log"
) || { runs=0; cov=0; ft=0; }
corpus=$(find "$grown" -type f | wc -l)
commit=$(git rev-parse HEAD 2>/dev/null || echo unknown)
# One line, its keys in order and a space after each colon and comma, as every
# line before it in the history is.
line=$(jq -rn --arg commit "$commit" --arg harness "$h" --argjson seed "$seed" --argjson runs "$runs" \
          --argjson cov "$cov" --argjson ft "$ft" --argjson corpus "$corpus" \
          '"{\"commit\": \($commit | tojson), \"corpus\": \($corpus), \"cov\": \($cov), \"ft\": \($ft), "
           + "\"harness\": \($harness | tojson), \"runs\": \($runs), \"seed\": \($seed), \"time\": \(now | floor)}"') || exit 2
echo "$line" >> "$store/history/$h.jsonl"
echo "$line"
exit 0
