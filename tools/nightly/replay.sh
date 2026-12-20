#!/usr/bin/env bash
# tools/nightly/replay.sh [--bin <binary>] <harness> <store>
#
# One harness's replay in the release-candidate's suite (`make test-rc`,
# docs/details/TESTING.md): the harness runs once over every input it already
# knows -- its checked-in crashes (crashes/<harness>/ beside the harness) and
# the latest grown corpus (<store>/corpus/<harness>/, fetched from the public
# nightly by tools/nightly/restore.sh) -- with no new fuzzing (-runs=0), so the
# result is the same on every run of the same tree.
#
# Unlike the nightly's scripts it is loud: it runs only where the logs are
# private, so on a failure it prints the harness, the input that broke it and
# the harness's report, and exits 1. 0 when every input ran cleanly; 2 when it
# could not run.
#
# --bin replaces build/fuzz/<harness> with a binary of the caller's (a
# stand-in), which is then run as it is.
#
# Needs: build/fuzz/<harness> (make build), setarch.
# Run by: make test-rc.
set -uo pipefail
standin=""
if [ "${1:-}" = --bin ]; then standin=${2:?--bin takes a binary}; shift 2; fi
usage="usage: tools/nightly/replay.sh [--bin <binary>] <harness> <store>"
h=${1:?$usage}
store=${2:?$usage}
cd "$(dirname "$0")/../.."
bin=${standin:-build/fuzz/$h}
[ -x "$bin" ] || { echo "replay.sh: $bin is missing (make build)" >&2; exit 2; }

# The harness's folder: tests/fuzzing/ or a library's own tests/fuzzing/.
src=$(ls tests/fuzzing/"$h".c libs/*/tests/fuzzing/"$h".c 2>/dev/null | head -n 1)
[ -n "$src" ] || { echo "replay.sh: $h is not a harness (no tests/fuzzing/$h.c)" >&2; exit 2; }
fdir=$(dirname "$src")

inputs=()
[ -d "$fdir/crashes/$h" ] && inputs+=("$fdir/crashes/$h")
[ -n "$(ls -A "$store/corpus/$h" 2>/dev/null)" ] && inputs+=("$store/corpus/$h")

work=$(mktemp -d) || exit 2
trap 'rm -rf "$work"' EXIT

# Address randomization off, as the nightly runs it, so a report's frames read
# the same as the finding's.
run() {
    if command -v setarch > /dev/null 2>&1 && [ -z "$standin" ]; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}

rc=0
run "$bin" -runs=0 -artifact_prefix="$work/" "${inputs[@]}" > "$work/replay.log" 2>&1 || rc=$?
known=0
for d in "${inputs[@]}"; do known=$(( known + $(find "$d" -type f | wc -l) )); done
if [ "$rc" = 0 ]; then
    echo "replay: $h: $known known inputs, clean"
    exit 0
fi
echo "replay: $h: FAILED (exit $rc) over $known known inputs" >&2
for a in "$work"/*; do
    [ -f "$a" ] && [ "$a" != "$work/replay.log" ] && echo "replay: $h: the input that broke it: $(basename "$a")" >&2
done
echo "replay: $h: the harness's report:" >&2
cat "$work/replay.log" >&2
exit 1
