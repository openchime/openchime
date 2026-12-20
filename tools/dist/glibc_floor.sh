#!/usr/bin/env bash
# tools/dist/glibc_floor.sh <binary>
#
# The release binary needs no glibc newer than 2.39. The floor is a shipped
# promise (docs/details/INSTALLING.md: Ubuntu 24.04+, Debian trixie+, RHEL 10+;
# older systems run the container image), and it is invisible in a passing
# build: a binary needing 2.40 links and runs perfectly on a newer machine,
# then fails to start on the distro it was built for. The release holds it by
# building on Ubuntu 24.04 (docs/ARCHITECTURE.md, ARCH-20).
#
# Needs: readelf (any architecture's binary).
# Run by: make dist PART=packages.
. "$(dirname "$0")/../common.sh"
need readelf "binutils"
floor=GLIBC_2.39
bin=${1:?usage: glibc_floor.sh <binary>}
have "$bin" "the release build makes it"
max=$(readelf --dyn-syms --wide "$bin" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -1)
[ -n "$max" ] || fail "$bin requires no versioned glibc symbol: not a dynamically linked glibc binary"
echo "$TEST: highest glibc symbol required: $max"
[ "$(printf '%s\n%s\n' "$max" "$floor" | sort -V | tail -1)" = "$floor" ] ||
    fail "$bin requires $max, above the supported floor $floor"
ok "$bin needs glibc ${floor#GLIBC_} at most"
