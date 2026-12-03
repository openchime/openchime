#!/usr/bin/env bash
# Build the committed libopus (static) from external/opus -- the release
# tarball as Xiph published it, committed (docs/details/VENDORS.md §1) -- into
# build/deps/opus-<version>[-arch|-win]. Nothing is downloaded.
#
#   tools/build/opus.sh            native (Linux; `make test` links it)
#   tools/build/opus.sh windows    cross-built with mingw-w64 for the Win32 client
#
# The client's codec: the daemon relays call audio without decoding it
# (ARCH-73), and links libopus only for read-aloud (tools/make/programs.mk).
# tools/build/media_wasm.sh builds the same sources for the web.
set -euo pipefail
# The machine's compile count (docs/details/TESTING.md, "One build at a time"): the
# build below is given it on its own command line, and no -j of a calling make
# reaches it through the environment.
unset MAKEFLAGS MFLAGS
JOBS="${OC_JOBS:-$("$(cd "$(dirname "$0")" && pwd)/jobs.sh")}"   # the compile count (jobs.sh)
NO_AUTOTOOLS="ACLOCAL=: AUTOCONF=: AUTOMAKE=: AUTOHEADER=:"

TARGET="${1:-native}"
# The version committed in external/opus; the build directories carry it.
OPUS_VERSION=1.6.1

cd "$(dirname "$0")/../.."
# Read from external/, built into build/deps/: the committed tree is only read.
EXT="$(pwd)/external"
mkdir -p build/deps
cd build/deps

SRC="${EXT}/opus"
[ -x "${SRC}/configure" ] || { echo "build_opus: external/opus is missing" >&2; exit 1; }

case "${TARGET}" in
  native)  DEST="opus-${OPUS_VERSION}${OC_ARCH:+-$OC_ARCH}"; HOST="${OC_ARCH:+--host=$OC_ARCH-linux-gnu}" ;;   # OC_ARCH: another architecture, with make's CC
  windows) DEST="opus-${OPUS_VERSION}-win"; HOST="--host=x86_64-w64-mingw32" ;;
  *) echo "build_opus: target is native or windows, not ${TARGET}" >&2; exit 2 ;;
esac

if [ ! -f "${DEST}/lib/libopus.a" ]; then
  echo "build_opus: building ${DEST} (static)"
  mkdir -p "${DEST}/build"
  (
    cd "${DEST}/build"
    # Out of tree: the committed sources are only read. The release tarball
    # ships a generated configure, so no autotools are needed.
    "${SRC}/configure" ${HOST} --prefix="$(cd .. && pwd)" \
      --disable-shared --enable-static --with-pic \
      --disable-doc --disable-extra-programs >/dev/null
    # The tarball's generated files are older than the sources a checkout
    # writes beside them, so make would regenerate them with automake, which
    # nothing here needs or installs: the regeneration commands are no-ops.
    make -j"$JOBS" $NO_AUTOTOOLS >/dev/null
    make install $NO_AUTOTOOLS >/dev/null
  )
fi

echo "build_opus: done: build/deps/${DEST}/lib/libopus.a, headers in build/deps/${DEST}/include"
