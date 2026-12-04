#!/usr/bin/env bash
# tools/dist/no_test_seams.sh <archive>...
#
# The release build carries none of the test seams and none of the harness. Every seam -- code a test
# drives the code through, that skips TLS, a password, the network or a
# check a deployment relies on -- has `_seam` in its name and is compiled only
# into the test builds (OC_TEST_SEAMS, tools/make/libs.mk; WRITING-TESTS.md
# §3). The harness -- what the nightly suite drives a program through: the
# client's driven mode, the daemon's barrier and held clock -- has `_harness`
# in its names and is compiled only into the harness build (OC_HARNESS,
# docs/STRUCTURE.md §4). So the archives the release programs are linked from,
# read before the link strips the names, define no symbol with `_seam` or
# `_harness` in it; one there would be code a person must never be able to
# reach, there for anything that came to call it.
#
# Needs: nm (any architecture's archive).
# Run by: make dist PART=packages.
. "$(dirname "$0")/../common.sh"
need nm "binutils"
[ $# -gt 0 ] || fail "usage: no_test_seams.sh <archive>..."
for a in "$@"; do have "$a" "the release build makes it"; done
syms=$(nm --defined-only "$@" 2>/dev/null | awk 'NF >= 3 {print $NF}')
seams=$(grep -E '_seam' <<< "$syms" | sort -u || true)
[ -z "$seams" ] || fail "the release build carries the test seams: $(printf '%s ' $seams)"
harness=$(grep -E '_harness' <<< "$syms" | sort -u || true)
[ -z "$harness" ] || fail "the release build carries the harness: $(printf '%s ' $harness)"
ok "the release build carries no test seam and no harness"
