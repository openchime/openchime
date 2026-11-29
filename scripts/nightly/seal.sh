#!/usr/bin/env bash
# scripts/nightly/seal.sh <store> <harness>
#
# Seals one harness's findings for the public repository's artifacts
# (docs/details/TESTING.md, "The nightly suite"): <store>/findings/<harness>/
# as a tar, the smallest files first, with a MANIFEST.json saying how many
# were included and how many left out for want of room; padded with zeros to
# exactly NIGHTLY_SEAL_BYTES (default 4 MiB); and encrypted with age to the
# recipient in tests/fuzz/nightly.pub, into <store>/sealed/<harness>.age.
#
# The sealed file is the same size every night, with no findings, one or many:
# its size says nothing, and only the private key's holder can open it
# (unseal.sh, file_findings.sh).
#
# AGE replaces `age` on PATH; NIGHTLY_RECIPIENT replaces the recipient file.
#
# Needs: age (Ubuntu's package), python3.
# Run by: .github/workflows/nightly.yml, after fuzz.sh or tsan.sh.
# Tested by: scripts/test/suite/nightly.sh.
set -euo pipefail
store=${1:?usage: scripts/nightly/seal.sh <store> <harness>}
h=${2:?usage: scripts/nightly/seal.sh <store> <harness>}
cd "$(dirname "$0")/../.."
age=${AGE:-age}
recipient=${NIGHTLY_RECIPIENT:-tests/fuzz/nightly.pub}
size=${NIGHTLY_SEAL_BYTES:-4194304}
[ -s "$recipient" ] || { echo "seal.sh: no recipient in $recipient" >&2; exit 2; }
mkdir -p "$store/sealed"
python3 -I - "$store/findings/$h" "$h" "$size" <<'PY' | "$age" -r "$(grep -v '^#' "$recipient" | head -n 1)" -o "$store/sealed/$h.age"
import io, json, os, sys, tarfile
src, harness, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
files = []
if os.path.isdir(src):
    for root, _, names in os.walk(src):
        for n in names:
            p = os.path.join(root, n)
            files.append((os.path.getsize(p), os.path.relpath(p, src), p))
files.sort()
blk = lambda n: (n + 511) // 512 * 512
room = size - 1024 - 2 * 512 - 4096          # the end blocks, the manifest's header and body
included, used = [], 0
for n, rel, p in files:
    need = 512 + blk(n)
    if used + need > room:
        continue
    included.append((rel, p))
    used += need
manifest = json.dumps({"harness": harness, "included": len(included),
                       "left_out": len(files) - len(included)}, sort_keys=True).encode()
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as t:
    def add(name, data):
        ti = tarfile.TarInfo(name); ti.size = len(data); ti.mtime = 0; ti.mode = 0o644
        t.addfile(ti, io.BytesIO(data))
    add("MANIFEST.json", manifest)
    for rel, p in included:
        add(rel, open(p, "rb").read())
data = buf.getvalue()
if len(data) > size:
    sys.exit("seal.sh: the tar outgrew its fixed size")
sys.stdout.buffer.write(data + b"\0" * (size - len(data)))
PY
echo "seal: $h sealed"
