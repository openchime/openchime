#!/usr/bin/env bash
# tools/nightly/restore.sh <job> <store> [repository]
#
# Restores a nightly job's store from the newest Actions artifacts of the
# nightly run (docs/details/TESTING.md, "The nightly suite"): for a harness's
# fuzzing job (fuzzing-<harness>), nightly-corpus-<harness> into
# <store>/corpus/<harness>/; for a fuzzing or sanitizer job (fuzzing-<harness>,
# threads, memory), nightly-history-<job> into <store>/history/; for the
# nightly suite (goldens), nightly-goldens into <store>/goldens/.
# A corpus or a history that is not there (the first night, or one expired
# after its 90 days) is an empty start, not a failure: an empty corpus is
# seeded (tools/nightly/fuzz.sh). The goldens are not: without them the
# nightly suite has nothing to compare with, so their absence fails here,
# saying they must be captured (tests/nightly/driver.h).
#
# The repository defaults to GITHUB_REPOSITORY. It asks GitHub through gh,
# with the token gh is given (GH_TOKEN, actions: read).
#
# Needs: gh, jq, unzip.
# Run by: .github/workflows/nightly.yml, before make fuzzing or make nightly.
set -euo pipefail
job=${1:?usage: tools/nightly/restore.sh <job> <store> [repository]}
store=${2:?usage: tools/nightly/restore.sh <job> <store> [repository]}
repo=${3:-${GITHUB_REPOSITORY:?no repository given and GITHUB_REPOSITORY unset}}
mkdir -p "$store/corpus" "$store/history"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The newest artifact of that name that has not expired: its id, or nothing.
newest() {
    gh api "repos/$repo/actions/artifacts?name=$1&per_page=100" > "$tmp/list.json"
    # Of the newest, the first GitHub lists.
    jq -r '[(.artifacts // [])[] | select(.expired | not)] | reverse
           | (max_by(.created_at // "") | .id) // ""' "$tmp/list.json"
}

fetch() {  # <artifact name> <directory to unpack into> [required]
    local id
    id=$(newest "$1")
    if [ -z "$id" ] && [ -n "${3:-}" ]; then
        echo "restore: $1: there is none: new goldens must be captured (OC_MODE=baseline make nightly, the" >&2
        echo "restore: manifest it prints committed as tests/nightly/data/goldens.manifest, the frames uploaded as $1)" >&2
        return 1
    fi
    if [ -z "$id" ]; then
        echo "restore: $1: none yet, starting empty"
        return 0
    fi
    gh api "repos/$repo/actions/artifacts/$id/zip" > "$tmp/$1.zip"
    unzip -q -o "$tmp/$1.zip" -d "$2"
    echo "restore: $1: artifact $id"
}

case "$job" in
    goldens)   mkdir -p "$store/goldens"; fetch nightly-goldens "$store/goldens" required; exit ;;
    fuzzing-*) h=${job#fuzzing-}; mkdir -p "$store/corpus/$h"; fetch "nightly-corpus-$h" "$store/corpus/$h" ;;
esac
fetch "nightly-history-$job" "$store/history"
