#!/usr/bin/env bash
# tools/nightly/unseal.sh <sealed file> <identity file> <directory>
#
# Opens what seal.sh sealed: decrypts it with the age identity (the private
# key, held only as a secret of the private repository) and unpacks the tar,
# its MANIFEST.json included, into <directory>; the padding is ignored.
#
# AGE replaces `age` on PATH.
#
# Needs: age, tar.
# Run by: file_findings.sh; a person.
set -euo pipefail
sealed=${1:?usage: tools/nightly/unseal.sh <sealed file> <identity file> <directory>}
identity=${2:?usage: tools/nightly/unseal.sh <sealed file> <identity file> <directory>}
out=${3:?usage: tools/nightly/unseal.sh <sealed file> <identity file> <directory>}
mkdir -p "$out"
tar=$(mktemp)
trap 'rm -f "$tar"' EXIT
"${AGE:-age}" -d -i "$identity" -o "$tar" "$sealed"
# As data and nothing else: no owner and no mode of the archive's choosing.
tar -xf "$tar" -C "$out" --no-same-owner --no-same-permissions
