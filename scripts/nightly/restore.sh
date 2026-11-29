#!/usr/bin/env bash
# scripts/nightly/restore.sh <harness> <store> [repository]
#
# Restores one harness's store from the newest Actions artifacts of the nightly
# run (docs/details/TESTING.md, "The nightly suite"): nightly-corpus-<harness>
# into <store>/corpus/<harness>/ and nightly-history-<harness> into
# <store>/history/. An artifact that is not there (the first night, or one
# expired after its 90 days) is an empty start, not a failure: the checked-in
# corpus is always fuzzed from too.
#
# The repository defaults to GITHUB_REPOSITORY. It asks GitHub through gh,
# with the token gh is given (GH_TOKEN, actions: read).
#
# Needs: gh, python3.
# Run by: .github/workflows/nightly.yml, before fuzz.sh or tsan.sh; and a
# person, before corpus_pull.sh.
# Tested by: scripts/test/suite/nightly.sh, against a stand-in gh.
set -euo pipefail
h=${1:?usage: scripts/nightly/restore.sh <harness> <store> [repository]}
store=${2:?usage: scripts/nightly/restore.sh <harness> <store> [repository]}
repo=${3:-${GITHUB_REPOSITORY:?no repository given and GITHUB_REPOSITORY unset}}
mkdir -p "$store/corpus/$h" "$store/history"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The newest artifact of that name that has not expired: its id, or nothing.
newest() {
    gh api "repos/$repo/actions/artifacts?name=$1&per_page=100" > "$tmp/list.json"
    python3 -I - "$tmp/list.json" <<'PY'
import json, sys
arts = [a for a in json.load(open(sys.argv[1])).get("artifacts", []) if not a.get("expired")]
arts.sort(key=lambda a: a.get("created_at", ""), reverse=True)
print(arts[0]["id"] if arts else "")
PY
}

fetch() {  # <artifact name> <directory to unpack into>
    local id
    id=$(newest "$1")
    if [ -z "$id" ]; then
        echo "restore: $1: none yet, starting empty"
        return 0
    fi
    gh api "repos/$repo/actions/artifacts/$id/zip" > "$tmp/$1.zip"
    python3 -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$tmp/$1.zip" "$2"
    echo "restore: $1: artifact $id"
}

fetch "nightly-corpus-$h" "$store/corpus/$h"
fetch "nightly-history-$h" "$store/history"
