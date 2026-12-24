#!/usr/bin/env bash
# tools/nightly/baseline.sh fetch|upload <store> <commit>
# tools/nightly/baseline.sh manifest <store>
# tools/nightly/baseline.sh pick <commit> <captured>
#
# The baseline frames the end-to-end proof compares key frames with
# (docs/details/TESTING.md §2.2c, tests/nightly/driver.h). Nothing of a
# baseline is in the repository: the frames and their manifest are kept in the
# bucket on the `oc-baseline` rclone remote, and a capture commits nothing.
#
#   baseline/<hash>/                 the frames, by the SHA-256 of their manifest
#   baseline/commits/<commit>.manifest
#                                    the manifest captured from that commit
#
# The manifest is uploaded after the frames, so a capture cut short is never
# picked. A commit uses the capture of the newest captured commit that is it or
# one of its ancestors: a commit that changes no frame needs no capture of its
# own, and a capture from another line of history is never used.
#
#   fetch   the capture for <commit> into <store>: its manifest as
#           <store>/baseline.manifest, its frames as <store>/baseline/ (make test-rc)
#   upload  <store>/baseline/ and <store>/baseline.manifest as the capture of
#           <commit> (make test-baseline)
#   manifest
#           <store>/baseline.manifest written from the frames in <store>/baseline/,
#           as the end-to-end proof writes it (tests/nightly/driver.h): groups of
#           flows captured on runners of their own, put together
#   pick    the newest commit named in the file <captured>, one full id a line,
#           that is <commit> or one of its ancestors; exit 1 when none is
#
# A baseline is captured only on the runner make test-rc compares on, by the
# test-baseline workflow (.github/workflows/test-baseline.yml), started by hand
# on staging for its tip when staging holds a change that means the frames to
# change; never on a person's machine, whose frames would not be the runner's.
#
# It stops, saying what to do, when the remote is not configured or holds no
# capture for the commit. The remote is the person's or the job's own rclone
# configuration: an `oc-baseline` remote whose root is the bucket.
#
# Needs: git, rclone, sha256sum.
# Run by: make test-rc (fetch), make test-baseline (manifest, upload).
set -euo pipefail
usage="usage: tools/nightly/baseline.sh fetch|upload <store> <commit>, manifest <store>, or pick <commit> <captured>"
op=${1:?$usage}
cd "$(dirname "$0")/../.."
remote=oc-baseline
capture="capture it with the test-baseline workflow (.github/workflows/test-baseline.yml), started by hand on staging for its tip"

full() { git rev-parse --verify -q "${1}^{commit}" || { echo "baseline: no such commit: $1" >&2; exit 2; }; }

pick() {
    local commit captured
    commit=$(full "$1") || exit 2
    captured=$2
    [ -f "$captured" ] || { echo "baseline: no list of captured commits: $captured" >&2; exit 2; }
    grep -q . "$captured" || return 0
    # Descendants before ancestors; the whole history is read, so nothing is cut off mid-pipe.
    git rev-list --topo-order "$commit" | { grep -Fx -f "$captured" || true; } | sed -n 1p
}

if [ "$op" = pick ]; then
    [ $# -eq 3 ] || { echo "$usage" >&2; exit 2; }
    got=$(pick "$2" "$3") || exit $?
    [ -n "$got" ] || { echo "baseline: no captured commit is $2 or one of its ancestors" >&2; exit 1; }
    echo "$got"
    exit 0
fi

if [ "$op" = manifest ]; then
    [ $# -eq 2 ] || { echo "$usage" >&2; exit 2; }
    [ -n "$(ls -A "$2/baseline" 2>/dev/null)" ] || { echo "baseline: nothing under $2/baseline" >&2; exit 1; }
    (cd "$2/baseline" && find . -type f -printf '%P\0' | LC_ALL=C sort -z | xargs -0 sha256sum | sed 's/^\([0-9a-f]*\) [ *]/\1 /') > "$2/baseline.manifest"
    echo "baseline: $(wc -l < "$2/baseline.manifest") files in the manifest"
    exit 0
fi

[ $# -eq 3 ] || { echo "$usage" >&2; exit 2; }
store=$2
commit=$(full "$3") || exit 2
manifest=$store/baseline.manifest

command -v rclone > /dev/null 2>&1 || { echo "baseline: rclone is not installed (tools/build/rclone.sh installs it)" >&2; exit 2; }
if ! rclone listremotes 2>/dev/null | grep -qx "${remote}:"; then
    echo "baseline: no '${remote}' rclone remote: configure one whose root is the bucket holding baseline/," >&2
    echo "baseline: and, if there is no capture for this commit yet, ${capture}" >&2
    exit 2
fi

case "$op" in
    fetch)
        rm -rf "$store/baseline" "$manifest"
        mkdir -p "$store/baseline"
        list=$(mktemp)
        trap 'rm -f "$list"' EXIT
        rclone lsf --files-only "${remote}:baseline/commits/" 2>/dev/null | sed -n 's/\.manifest$//p' > "$list" || true
        from=$(pick "$commit" "$list")
        [ -n "$from" ] || { echo "baseline: the bucket holds no capture for ${commit:0:8} or any of its ancestors: ${capture}" >&2; exit 1; }
        rclone copyto "${remote}:baseline/commits/${from}.manifest" "$manifest"
        [ -s "$manifest" ] || { echo "baseline: the manifest captured from ${from:0:8} is empty" >&2; exit 1; }
        hash=$(sha256sum "$manifest" | cut -d' ' -f1)
        rclone copy --fast-list "${remote}:baseline/${hash}" "$store/baseline"
        [ -n "$(ls -A "$store/baseline")" ] || { echo "baseline: the bucket holds no frames for the manifest captured from ${from:0:8} (baseline/${hash})" >&2; exit 1; }
        echo "baseline: fetched the capture of ${from:0:8} (baseline/${hash}) for ${commit:0:8}"
        ;;
    upload)
        [ -n "$(ls -A "$store/baseline" 2>/dev/null)" ] || { echo "baseline: nothing under $store/baseline to upload" >&2; exit 1; }
        [ -s "$manifest" ] || { echo "baseline: no $manifest: make test-baseline writes it" >&2; exit 1; }
        hash=$(sha256sum "$manifest" | cut -d' ' -f1)
        rclone copy --fast-list "$store/baseline" "${remote}:baseline/${hash}"
        rclone copyto "$manifest" "${remote}:baseline/commits/${commit}.manifest"
        echo "baseline: uploaded baseline/${hash} as the capture of ${commit:0:8}"
        ;;
    *)
        echo "$usage" >&2
        exit 2
        ;;
esac
