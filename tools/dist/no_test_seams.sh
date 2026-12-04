#!/usr/bin/env bash
# tools/dist/no_test_seams.sh <archive>...
#
# The release build carries none of the test seams. Every seam -- code a test
# drives the code through, that skips TLS, a password, the network or a
# check a deployment relies on -- has `_seam` in its name and is compiled only
# into the test builds (OC_TEST_SEAMS, tools/make/libs.mk; WRITING-TESTS.md
# §3). So the archives the release programs are linked from, read before the link
# strips the names, define no symbol with `_seam` in it; one there would be
# code that skips a safety check, there for anything that came to call it.
#
# Needs: nm (any architecture's archive).
# Run by: make dist PART=packages.
. "$(dirname "$0")/../common.sh"
need nm "binutils"
[ $# -gt 0 ] || fail "usage: no_test_seams.sh <archive>..."
for a in "$@"; do have "$a" "the release build makes it"; done
seams=$(nm --defined-only "$@" 2>/dev/null | awk 'NF >= 3 {print $NF}' | grep -E '_seam' | sort -u || true)
[ -z "$seams" ] || fail "the release build carries the test seams: $(printf '%s ' $seams)"
ok "the release build carries no test seam"
