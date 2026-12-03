#!/usr/bin/env bash
# Refresh external/ca-roots/cacert.pem, the root certificates every outbound
# HTTPS client verifies against (ARCH-10), as curl publishes them.
#
# The roots are Mozilla's: the set Firefox trusts for websites, as curl
# extracts it from NSS's certdata.txt and publishes by date. They are compiled
# into the binaries rather than read from the host (the build turns this file
# into build/gen/ca_roots.c, tools/make/libs.mk), so what the daemon and the
# clients trust is a build fact -- the same on every distribution, in a
# container with no ca-certificates package, and on Windows.
#
# The file is committed as curl publishes it; the build never fetches it. This
# script runs only when the roots are refreshed, which is part of cutting a
# release: take the newest dated extract and its published sum from
# https://curl.se/docs/caextract.html, set both below, run this, and commit the
# file (and its date and sum in docs/details/VENDORS.md).
set -euo pipefail

CA_ROOTS_DATE="2026-09-25"
CA_ROOTS_SHA256="a41b5d356aea97a529fe27e0f7316d2f9d946d75927476cf9cf1b90637d00505"

cd "$(dirname "$0")/../.."
PEM="$(mktemp)"
trap 'rm -f "$PEM"' EXIT
URL="https://curl.se/ca/cacert-${CA_ROOTS_DATE}.pem"

echo "update_ca_roots: downloading ${URL}"
curl -fsSL -o "$PEM" "$URL"
got="$(sha256sum "$PEM" | cut -d" " -f1)"
if [ "$got" != "$CA_ROOTS_SHA256" ]; then
  echo "update_ca_roots: SHA-256 MISMATCH for ${URL}" >&2
  echo "  expected ${CA_ROOTS_SHA256}" >&2
  echo "  got      ${got}" >&2
  exit 1
fi
echo "update_ca_roots: sha256 ok (${got})"

cp "$PEM" external/ca-roots/cacert.pem
echo "update_ca_roots: wrote external/ca-roots/cacert.pem ($(grep -c 'BEGIN CERTIFICATE' "$PEM") roots, Mozilla as of ${CA_ROOTS_DATE})"
