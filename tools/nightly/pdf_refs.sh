#!/usr/bin/env bash
# tools/nightly/pdf_refs.sh [--from <dir>] [--check]
#
# The two renderers pdfkit is compared with each night (docs/details/PDFKIT.md §8):
# MuPDF's `mutool`, built from its released source, and PDFium, as bblanchon's
# pdfium-binaries builds it. Both are fetched, checked against the hashes below and
# refused when they differ, and put in build/deps/pdf-refs/. Neither is linked into
# anything that ships, and nothing but the nightly suite runs this: MuPDF is under the
# AGPL and is only run, as a program of its own.
#
#   --from <dir>   take the two archives from <dir> instead of the network
#   --check        only fetch and check them; build nothing
#
# Needs: curl, sha256sum, tar, make and a C compiler.
# Run by: make nightly.
set -euo pipefail
unset MAKEFLAGS MFLAGS

MUPDF_VERSION=1.28.7
MUPDF_SHA256=4052527c5064dc15033f8c2d842665afd409be520c9f52945ef703e5dec9d3ea
MUPDF_URL="https://mupdf.com/downloads/archive/mupdf-$MUPDF_VERSION-source.tar.gz"
PDFIUM_VERSION=8206
PDFIUM_SHA256=d9a0530e58ba813240eb699ad47c1c699e4dd6f967941b4a76ca1e9e61f38d89
PDFIUM_URL="https://github.com/bblanchon/pdfium-binaries/releases/download/chromium/$PDFIUM_VERSION/pdfium-linux-x64.tgz"

from="" check=""
while [ $# -gt 0 ]; do
    case "$1" in
        --from) from=${2:?--from takes a directory}; shift 2 ;;
        --check) check=1; shift ;;
        *) echo "usage: tools/nightly/pdf_refs.sh [--from <dir>] [--check]" >&2; exit 2 ;;
    esac
done
[ -z "$from" ] || from=$(cd "$from" && pwd)
root=$(cd "$(dirname "$0")/../.." && pwd)
dest="$root/build/deps/pdf-refs"
mkdir -p "$dest"
cd "$dest"

# $1 its file, $2 its hash, $3 where it is
get() {
    if [ -n "$from" ]; then cp "$from/$1" "$1.part"
    elif [ -f "$1" ]; then mv "$1" "$1.part"
    else curl -fsSL --retry 3 -o "$1.part" "$3"; fi
    if ! printf '%s  %s\n' "$2" "$1.part" | sha256sum -c --quiet - > /dev/null 2>&1; then
        rm -f "$1.part"
        echo "pdf_refs: $1 is not the file that is pinned (SHA-256 $2)" >&2
        exit 1
    fi
    mv "$1.part" "$1"
}
get "mupdf-$MUPDF_VERSION.tar.gz" "$MUPDF_SHA256" "$MUPDF_URL"
get "pdfium-$PDFIUM_VERSION.tgz" "$PDFIUM_SHA256" "$PDFIUM_URL"
[ -z "$check" ] || { echo "pdf_refs: both are as pinned"; exit 0; }

if [ ! -x "mupdf-$MUPDF_VERSION/mutool" ]; then
    mkdir -p "mupdf-$MUPDF_VERSION/src"
    tar xzf "mupdf-$MUPDF_VERSION.tar.gz" -C "mupdf-$MUPDF_VERSION/src" --strip-components=1
    make -C "mupdf-$MUPDF_VERSION/src" -j"$("$root/tools/build/jobs.sh")" build=release HAVE_X11=no HAVE_GLUT=no HAVE_CURL=no build/release/mutool > "mupdf-$MUPDF_VERSION/build.log" 2>&1 ||
        { tail -20 "mupdf-$MUPDF_VERSION/build.log" >&2; exit 1; }
    cp "mupdf-$MUPDF_VERSION/src/build/release/mutool" "mupdf-$MUPDF_VERSION/mutool"
fi
if [ ! -f "pdfium-$PDFIUM_VERSION/lib/libpdfium.so" ]; then
    mkdir -p "pdfium-$PDFIUM_VERSION"
    tar xzf "pdfium-$PDFIUM_VERSION.tgz" -C "pdfium-$PDFIUM_VERSION"
fi
ln -sfn "mupdf-$MUPDF_VERSION/mutool" mutool
ln -sfn "pdfium-$PDFIUM_VERSION/lib/libpdfium.so" libpdfium.so
echo "pdf_refs: MuPDF $MUPDF_VERSION and PDFium $PDFIUM_VERSION are in build/deps/pdf-refs"
