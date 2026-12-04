#!/usr/bin/env bash
# tools/build/tested_tree.sh record <tested|built> | has <tree> <tested|built>
#
# The trees `make test` passed on (tested) and `make build` built (built),
# newest first, ten at most of each, in build/ with everything else the build
# writes (oc-tested-tree, oc-built-tree). `record` adds the working tree as it is now,
# untracked files included, computed in an index of its own so the real one is
# untouched: what the commit that follows will hold. `has <tree> <kind>` exits 0
# when <tree> is one of them, which is how the pre-push hook (.githooks/pre-push)
# tells a push that was tested and built from one that was not.
#
# Run by: make test (record tested) and make build (record built), each its
# last step, on a pass; .githooks/pre-push (has).
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
usage() { echo "usage: tools/build/tested_tree.sh record <tested|built> | has <tree> <tested|built>" >&2; exit 2; }
stamp_of() {
    case "$1" in tested|built) printf 'build/oc-%s-tree' "$1" ;; *) usage ;; esac
}
case "${1:-}" in
    record)
        stamp=$(stamp_of "${2:-}")
        index=$(mktemp)
        trap 'rm -f "$index"' EXIT
        # From the real index, so a tracked file an ignore rule matches is
        # counted as the commit will count it.
        cp "$(git rev-parse --git-path index)" "$index"
        GIT_INDEX_FILE="$index" git add -A
        tree=$(GIT_INDEX_FILE="$index" git write-tree)
        mkdir -p build
        { printf '%s\n' "$tree"; if [ -f "$stamp" ]; then head -n 9 "$stamp"; fi; } > "$stamp.new"
        mv "$stamp.new" "$stamp"
        echo "$2: tree ${tree:0:12} recorded for the pre-push hook"
        ;;
    has)
        [ -n "${2:-}" ] || usage
        stamp=$(stamp_of "${3:-}")
        grep -qxF "$2" "$stamp" 2>/dev/null
        ;;
    *)
        usage
        ;;
esac
