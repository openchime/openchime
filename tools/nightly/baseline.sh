#!/usr/bin/env bash
# tools/nightly/baseline.sh fetch|upload <store>
#
# The baseline frames the end-to-end proof compares key frames with
# (docs/details/TESTING.md, tests/nightly/driver.h), kept in the bucket by the
# SHA-256 of the manifest that names them, tests/nightly/data/baseline.manifest:
# baseline/<hash>/ on the `oc-baseline` rclone remote. A set is used only once
# its manifest is committed, so uploading one changes nothing until then.
#
#   fetch   the set for the committed manifest into <store>/baseline/ (make test-rc)
#   upload  <store>/baseline/ as the set for the manifest in the tree (make test-baseline)
#
# A baseline is captured only on the runner make test-rc compares on, by the
# test-baseline workflow (.github/workflows/test-baseline.yml), started by hand
# on staging for its tip when staging holds a change that means the frames to
# change; never on a person's machine, whose frames would not be the runner's.
#
# It stops, saying what to do, when the remote is not configured or holds no
# set for the manifest. The remote is the person's or the job's own rclone
# configuration: an `oc-baseline` remote whose root is the bucket.
#
# Needs: rclone, sha256sum.
# Run by: make test-rc (fetch), make test-baseline (upload).
set -euo pipefail
usage="usage: tools/nightly/baseline.sh fetch|upload <store>"
op=${1:?$usage}
store=${2:?$usage}
cd "$(dirname "$0")/../.."
manifest=tests/nightly/data/baseline.manifest
remote=oc-baseline

command -v rclone > /dev/null 2>&1 || { echo "baseline: rclone is not installed (tools/build/rclone.sh installs it)" >&2; exit 2; }
if ! rclone listremotes 2>/dev/null | grep -qx "${remote}:"; then
    echo "baseline: no '${remote}' rclone remote: configure one whose root is the bucket holding baseline/," >&2
    echo "baseline: and, if there is no set for this manifest yet, capture it with the test-baseline workflow (.github/workflows/test-baseline.yml), started by hand on staging for its tip" >&2
    exit 2
fi
[ -s "$manifest" ] || { echo "baseline: no $manifest: capture the baseline with the test-baseline workflow (.github/workflows/test-baseline.yml)" >&2; exit 2; }
hash=$(sha256sum "$manifest" | cut -d' ' -f1)
where="${remote}:baseline/${hash}"

case "$op" in
    fetch)
        rm -rf "$store/baseline"
        mkdir -p "$store/baseline"
        rclone copy --fast-list "$where" "$store/baseline"
        if [ -z "$(ls -A "$store/baseline")" ]; then
            echo "baseline: the bucket holds no set for this manifest (baseline/${hash}): capture it with the test-baseline workflow (.github/workflows/test-baseline.yml), started by hand on staging for its tip" >&2
            exit 1
        fi
        echo "baseline: fetched baseline/${hash}"
        ;;
    upload)
        [ -n "$(ls -A "$store/baseline" 2>/dev/null)" ] || { echo "baseline: nothing under $store/baseline to upload" >&2; exit 1; }
        rclone copy --fast-list "$store/baseline" "$where"
        echo "baseline: uploaded baseline/${hash}; commit $manifest to use it"
        ;;
    *)
        echo "$usage" >&2
        exit 2
        ;;
esac
