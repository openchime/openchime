#!/usr/bin/env bash
# Cross-build the committed mbedTLS (static, Windows) from external/mbedtls
# (docs/details/VENDORS.md §1) with mingw-w64 into build/deps/mbedtls-<ver>-win/ — a
# separate tree from the native build so the two don't clobber each other.
# Nothing is downloaded. Gitignored output; reproduced by this script.
set -euo pipefail
# The machine's compile count (docs/details/TESTING.md, "One build at a time"): the
# build below is given it on its own command line, and no -j of a calling make
# reaches it through the environment.
unset MAKEFLAGS MFLAGS
JOBS="${OC_JOBS:-$("$(cd "$(dirname "$0")" && pwd)/jobs.sh")}"   # the compile count (jobs.sh)

# The version committed in external/mbedtls; the build directory carries it.
MBEDTLS_VERSION=3.6.7
CC="x86_64-w64-mingw32-gcc"
AR="x86_64-w64-mingw32-ar"

cd "$(dirname "$0")/../.."
# Read from external/, built into build/deps/: the committed tree is only read.
EXT="$(pwd)/external"
mkdir -p build/deps
cd build/deps

# The committed tree, and that it is the version the build directory is named
# for (tools/build/mbedtls.sh makes the same check).
TREE="${EXT}/mbedtls"
have="$(sed -n 's/^#define MBEDTLS_VERSION_STRING  *"\(.*\)"$/\1/p' "${TREE}/include/mbedtls/build_info.h" 2>/dev/null || true)"
[ -n "${have}" ] || { echo "build_mbedtls_windows: external/mbedtls is missing" >&2; exit 1; }
[ "${have}" = "${MBEDTLS_VERSION}" ] || { echo "build_mbedtls_windows: external/mbedtls is ${have}; this script builds ${MBEDTLS_VERSION}" >&2; exit 1; }

SRC="mbedtls-${MBEDTLS_VERSION}-win"

# No MBEDTLS_THREADING edit here, deliberately -- tools/build/mbedtls.sh enables
# MBEDTLS_THREADING_C + MBEDTLS_THREADING_PTHREAD and this script does not.
#
# That is not an oversight and not a divergence to reconcile. The native script's
# stated reason is its TEST SUITE, which drives several TLS clients concurrently;
# that suite is a Linux binary and never runs here. The Windows front-ends run the
# same app-core, but nothing in it shares an mbedTLS context between threads:
# the core starts threads (net.c, the call engine, the recorder, the player,
# dictation), but each TLS context is used by one thread only, and libs/ocnet/src/ocn/tls.h
# keeps mbedtls_entropy_context and mbedtls_ctr_drbg_context as per-struct
# members, so every TLS context owns its own RNG.
#
# If that ever stops being true, the fix is NOT to copy the native flags:
# MBEDTLS_THREADING_PTHREAD is wrong for mingw, which needs MBEDTLS_THREADING_ALT
# plus an implementation of the mutex callbacks.
if [ ! -f "${SRC}/library/libmbedtls.a" ]; then
  if [ ! -d "${SRC}" ]; then
    echo "build_mbedtls_windows: copying ${TREE} to build/deps/${SRC}"
    # Upstream's make builds in place, so what is built is a copy: the
    # committed tree is only read. Under another name until it is whole.
    rm -rf "${SRC}.new"
    cp -a "${TREE}" "${SRC}.new"
    mv "${SRC}.new" "${SRC}"
  fi
  echo "build_mbedtls_windows: cross-building static libraries (mingw)"
  make -C "${SRC}" -j"$JOBS" CC="${CC}" AR="${AR}" WINDOWS_BUILD=1 lib
fi

echo "build_mbedtls_windows: done: libs in build/deps/${SRC}/library"
