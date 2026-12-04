#!/usr/bin/env bash
# The media libraries for the web client (docs/details/WEB.md): libvpx, libopus and
# speexdsp built with Emscripten into build/deps/wasm/{libvpx,opus,speexdsp}, from
# the same sources as natively, committed in external/libvpx,
# external/opus and build/deps/speexdsp.
# Run by make (tools/make/web.mk), which puts the pinned Emscripten on PATH.
#
# libvpx is VP9 only and real-time only, as natively; its x86 assembly is
# nothing to wasm, so it builds the generic C paths with wasm SIMD left to the
# compiler. Threads are kept: the encoder's row threads run as Web Workers.
set -euo pipefail
# The machine's compile count (docs/details/TESTING.md, "One build at a time"): the
# build below is given it on its own command line, and no -j of a calling make
# reaches it through the environment.
unset MAKEFLAGS MFLAGS
JOBS="${OC_JOBS:-$("$(cd "$(dirname "$0")" && pwd)/jobs.sh")}"   # the compile count (jobs.sh)
# Emscripten compiles its own system libraries on first use, several at once
# unless told: one.
export EMCC_CORES=1
cd "$(dirname "$0")/../.."
command -v emcc >/dev/null || { echo "build_media_wasm: emcc not on PATH (make fetches it: tools/make/deps.mk)" >&2; exit 1; }
mkdir -p build/deps/wasm
# opus and speexdsp ship generated autotools files older than the sources a
# checkout writes beside them, so make would regenerate them with automake,
# which nothing here needs or installs: the regeneration commands are no-ops,
# as in tools/build/opus.sh and speexdsp.sh. libvpx's configure is not autotools.
NO_AUTOTOOLS="ACLOCAL=: AUTOCONF=: AUTOMAKE=: AUTOHEADER=:"

OUT=build/deps/wasm/opus
if [ ! -f "$OUT/lib/libopus.a" ]; then
  echo "build_media_wasm: opus"
  rm -rf "$OUT"; mkdir -p "$OUT/build"
  ( cd "$OUT/build"
    emconfigure "$OLDPWD/external/opus/configure" --host=wasm32-unknown-emscripten \
      --prefix="$(cd .. && pwd)" --disable-shared --enable-static --disable-doc --disable-extra-programs \
      --disable-intrinsics --disable-rtcd --disable-stack-protector CFLAGS="-O2 -pthread" >/dev/null
    emmake make -j"$JOBS" $NO_AUTOTOOLS >/dev/null && emmake make install $NO_AUTOTOOLS >/dev/null )
fi

OUT=build/deps/wasm/speexdsp
if [ ! -f "$OUT/lib/libspeexdsp.a" ]; then
  echo "build_media_wasm: speexdsp"
  rm -rf "$OUT"; mkdir -p "$OUT/build"
  ( cd "$OUT/build"
    emconfigure "$OLDPWD/external/speexdsp/configure" --host=wasm32-unknown-emscripten \
      --prefix="$(cd .. && pwd)" --disable-shared --enable-static --disable-examples \
      --disable-sse --disable-neon CFLAGS="-O2 -pthread" >/dev/null
    emmake make -j"$JOBS" $NO_AUTOTOOLS >/dev/null && emmake make install $NO_AUTOTOOLS >/dev/null )
fi

OUT=build/deps/wasm/libvpx
if [ ! -f "$OUT/lib/libvpx.a" ]; then
  echo "build_media_wasm: libvpx"
  rm -rf "$OUT"; mkdir -p "$OUT/build"
  ( cd "$OUT/build"
    # generic-gnu: no target assembly; emconfigure supplies emcc as the compiler.
    emconfigure "$OLDPWD/external/libvpx/configure" --target=generic-gnu \
      --prefix="$(cd .. && pwd)" \
      --disable-vp8 --enable-vp9 --enable-realtime-only \
      --disable-examples --disable-tools --disable-docs --disable-unit-tests \
      --disable-shared --enable-static --enable-pic \
      --extra-cflags="-O2 -pthread" >/dev/null
    emmake make -j"$JOBS" >/dev/null && emmake make install >/dev/null )
fi
echo "build_media_wasm: built build/deps/wasm/{opus,speexdsp,libvpx}"
