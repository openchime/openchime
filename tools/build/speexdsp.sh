#!/usr/bin/env bash
# Build the committed speexdsp (static) from external/speexdsp -- the
# release tarball as Xiph published it, committed (docs/details/VENDORS.md §1) -- into
# build/deps/speexdsp-<version>[-arch|-win]. Nothing is downloaded.
#
#   tools/build/speexdsp.sh            native (Linux; `make test` links it)
#   tools/build/speexdsp.sh windows    cross-built with mingw-w64 for the Win32 client
#
# Client-side only: its acoustic echo canceller keeps the client's own playback
# out of the microphone for voice input (ARCH-112, docs/details/AUDIO.md §6). The daemon
# never links it. tools/build/media_wasm.sh builds the same sources for the web.
set -euo pipefail
# The machine's compile count (docs/details/TESTING.md, "One build at a time"): the
# build below is given it on its own command line, and no -j of a calling make
# reaches it through the environment.
unset MAKEFLAGS MFLAGS
JOBS="${OC_JOBS:-$("$(cd "$(dirname "$0")" && pwd)/jobs.sh")}"   # the compile count (jobs.sh)
NO_AUTOTOOLS="ACLOCAL=: AUTOCONF=: AUTOMAKE=: AUTOHEADER=:"

TARGET="${1:-native}"
# The version committed in external/speexdsp; the build directories carry it.
SPEEXDSP_VERSION=1.2.1

cd "$(dirname "$0")/../.."
# Read from external/, built into build/deps/: the committed tree is only read.
EXT="$(pwd)/external"
mkdir -p build/deps
cd build/deps

SRC="${EXT}/speexdsp"
[ -x "${SRC}/configure" ] || { echo "build_speexdsp: external/speexdsp is missing" >&2; exit 1; }

case "${TARGET}" in
  native)  DEST="speexdsp-${SPEEXDSP_VERSION}${OC_ARCH:+-$OC_ARCH}"; HOST="${OC_ARCH:+--host=$OC_ARCH-linux-gnu}" ;;   # OC_ARCH: another architecture, with make's CC
  windows) DEST="speexdsp-${SPEEXDSP_VERSION}-win"; HOST="--host=x86_64-w64-mingw32" ;;
  *) echo "build_speexdsp: target is native or windows, not ${TARGET}" >&2; exit 2 ;;
esac

if [ ! -f "${DEST}/lib/libspeexdsp.a" ]; then
  echo "build_speexdsp: building ${DEST} (static, floating point)"
  mkdir -p "${DEST}/build"
  (
    cd "${DEST}/build"
    # Out of tree: the committed sources are only read. The release tarball
    # ships a generated configure, so no autotools are needed.
    "${SRC}/configure" ${HOST} --prefix="$(cd .. && pwd)" \
      --disable-shared --enable-static --with-pic --disable-examples >/dev/null
    # The tarball's generated files are older than the sources a checkout
    # writes beside them, so make would regenerate them with automake, which
    # nothing here needs or installs: the regeneration commands are no-ops.
    make -j"$JOBS" $NO_AUTOTOOLS >/dev/null
    make install $NO_AUTOTOOLS >/dev/null
  )
fi

echo "build_speexdsp: done: build/deps/${DEST}/lib/libspeexdsp.a, headers in build/deps/${DEST}/include"
