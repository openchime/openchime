#!/usr/bin/env bash
# scripts/nightly/corpus_pull.sh <harness> <store>
#
# Brings what the nightly run learned into the tree (docs/details/TESTING.md,
# "The nightly suite"): adds to tests/fuzz/corpus/<harness>/ only the inputs
# from <store>/corpus/<harness>/ that reach coverage the checked-in corpus
# does not (libFuzzer's -merge=1 into the existing directory), and removes
# nothing. A person runs it, with a store restored by restore.sh, and the new
# files go in an ordinary pull request: nothing adds to the tree by itself.
#
# NIGHTLY_HARNESS_BIN replaces build/fuzz/<harness> (the test's stand-in).
#
# Needs: build/fuzz/<harness> (make build-nightly).
# Run by: a person.
# Tested by: scripts/test/suite/nightly.sh.
set -euo pipefail
h=${1:?usage: scripts/nightly/corpus_pull.sh <harness> <store>}
store=${2:?usage: scripts/nightly/corpus_pull.sh <harness> <store>}
cd "$(dirname "$0")/../.."
bin=${NIGHTLY_HARNESS_BIN:-build/fuzz/$h}
[ -x "$bin" ] || { echo "corpus_pull.sh: $bin is missing (make build-nightly)" >&2; exit 2; }
[ -d "$store/corpus/$h" ] || { echo "corpus_pull.sh: $store/corpus/$h has no grown corpus" >&2; exit 2; }
mkdir -p "tests/fuzz/corpus/$h"
before=$(find "tests/fuzz/corpus/$h" -type f | wc -l)
"$bin" -merge=1 "tests/fuzz/corpus/$h" "$store/corpus/$h" > /dev/null 2>&1
after=$(find "tests/fuzz/corpus/$h" -type f | wc -l)
echo "corpus_pull: $h: $((after - before)) input(s) added that reach new coverage, $before kept"
