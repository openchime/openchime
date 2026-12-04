#!/usr/bin/env bash
# tools/nightly/seal.sh <store> <harness>
#
# Seals one harness's findings for the public repository's artifacts
# (docs/details/TESTING.md, "The nightly suite"): <store>/findings/<harness>/
# as a tar, the smallest files first, with a MANIFEST.json saying how many
# were included and how many left out for want of room; padded with zeros to
# exactly NIGHTLY_SEAL_BYTES (default 4 MiB); and encrypted with age to the
# recipient in tools/nightly/nightly.pub, into <store>/sealed/<harness>.age.
#
# The sealed file is the same size every night, with no findings, one or many:
# its size says nothing, and only the private key's holder can open it
# (unseal.sh, file_findings.sh).
#
# AGE replaces `age` on PATH; NIGHTLY_RECIPIENT replaces the recipient file.
#
# Needs: age (Ubuntu's package), GNU tar and find, jq.
# Run by: .github/workflows/nightly.yml, after fuzz.sh or sanitizer.sh.
set -euo pipefail
store=${1:?usage: tools/nightly/seal.sh <store> <harness>}
h=${2:?usage: tools/nightly/seal.sh <store> <harness>}
cd "$(dirname "$0")/../.."
age=${AGE:-age}
recipient=${NIGHTLY_RECIPIENT:-tools/nightly/nightly.pub}
size=${NIGHTLY_SEAL_BYTES:-4194304}
[ -s "$recipient" ] || { echo "seal.sh: no recipient in $recipient" >&2; exit 2; }
mkdir -p "$store/sealed"
src="$store/findings/$h"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# The files, smallest first, and of those the ones there is room for: a file
# takes its header block and its bytes rounded up to whole blocks.
room=$((size - 1024 - 2 * 512 - 4096))      # the end blocks, the manifest's header and body
: > "$work/all"
if [ -d "$src" ]; then
    find "$src" -type f -printf '%s\t%P\n' | LC_ALL=C sort -t "$(printf '\t')" -k1,1n -k2 > "$work/all"
fi
read -r included left_out < <(awk -F '\t' -v room="$room" -v list="$work/list" '
    BEGIN { printf "" > list }
    {
        need = 512 + int(($1 + 511) / 512) * 512
        if (used + need > room) { out++; next }
        used += need
        print substr($0, length($1) + 2) > list
        inc++
    }
    END { print inc + 0, out + 0 }' "$work/all")
mkdir "$work/manifest"
jq -cnS --arg harness "$h" --argjson included "$included" --argjson left_out "$left_out" \
    '{ harness: $harness, included: $included, left_out: $left_out }' > "$work/manifest/MANIFEST.json"

# The tar: the manifest, then the files, each as itself and nothing of this
# machine (no owner, no time), in 512-byte records so its size is its content's.
args=(-b 1 --format=ustar --mtime=@0 --mode=0644 --owner=0 --group=0 --numeric-owner
      -cf "$work/sealed.tar" -C "$work/manifest" MANIFEST.json)
if [ -s "$work/list" ]; then
    args+=(-C "$(cd "$src" && pwd)" --no-recursion --verbatim-files-from -T "$work/list")
fi
tar "${args[@]}"
n=$(stat -c %s "$work/sealed.tar")
[ "$n" -le "$size" ] || { echo "seal.sh: the tar outgrew its fixed size" >&2; exit 1; }
{ cat "$work/sealed.tar"; head -c "$((size - n))" /dev/zero; } |
    "$age" -r "$(grep -v '^#' "$recipient" | head -n 1)" -o "$store/sealed/$h.age"
echo "seal: $h sealed"
