#!/usr/bin/env bash
# scripts/nightly/unseal.sh <sealed file> <identity file> <directory>
#
# Opens what seal.sh sealed: decrypts it with the age identity (the private
# key, held only as a secret of the private repository) and unpacks the tar,
# its MANIFEST.json included, into <directory>; the padding is ignored.
#
# AGE replaces `age` on PATH.
#
# Needs: age, python3.
# Run by: file_findings.sh; a person.
# Tested by: scripts/test/suite/nightly.sh.
set -euo pipefail
sealed=${1:?usage: scripts/nightly/unseal.sh <sealed file> <identity file> <directory>}
identity=${2:?usage: scripts/nightly/unseal.sh <sealed file> <identity file> <directory>}
out=${3:?usage: scripts/nightly/unseal.sh <sealed file> <identity file> <directory>}
mkdir -p "$out"
"${AGE:-age}" -d -i "$identity" "$sealed" | python3 -I -c '
import io, sys, tarfile
with tarfile.open(fileobj=io.BytesIO(sys.stdin.buffer.read()), mode="r:") as t:
    t.extractall(sys.argv[1], filter="data")' "$out"
