#!/usr/bin/env bash
# mbedTLS for the web client (docs/details/WEB.md): the native build's configured copy
# of the committed tree (external/mbedtls, docs/details/VENDORS.md §1), copied and
# built with Emscripten into build/deps/wasm/mbedtls, beside the native build it must
# not touch. Nothing is downloaded. Run by make (tools/make/web.mk), which puts the
# pinned Emscripten on PATH.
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
# The version committed in external/mbedtls (tools/build/mbedtls.sh).
MBEDTLS_VERSION=3.6.7
SRC="build/deps/mbedtls-${MBEDTLS_VERSION}"
OUT=build/deps/wasm/mbedtls
if [ -f "$OUT/library/libmbedtls.a" ]; then echo "build_mbedtls_wasm: already built -- $OUT"; exit 0; fi
command -v emcc >/dev/null || { echo "build_mbedtls_wasm: emcc not on PATH (make fetches it: tools/make/deps.mk)" >&2; exit 1; }
mkdir -p build/deps/wasm
# The native script's lock (tools/build/mbedtls.sh), held while its copy is
# made and copied again: under `make -j` the native build may be copying or
# configuring it at this moment, and a copy taken before its threading edit
# would build a wasm library without threads.
if command -v flock >/dev/null; then
  exec {lock_fd}>"build/deps/.mbedtls-${MBEDTLS_VERSION}.lock"
  flock "${lock_fd}"
fi
# The configured copy, made by the native script when it is not there yet.
[ -d "$SRC" ] || OC_MBEDTLS_LOCKED=1 tools/build/mbedtls.sh sources
rm -rf "$OUT"
rsync -a --exclude '*.o' --exclude '*.a' --exclude '*.d' "$SRC/" "$OUT/"
if [ -n "${lock_fd:-}" ]; then exec {lock_fd}>&-; fi
emmake make -C "$OUT/library" -j"$JOBS" static CC=emcc AR=emar CFLAGS="-O2 -pthread"
echo "build_mbedtls_wasm: built $OUT/library/libmbed{tls,x509,crypto}.a"
