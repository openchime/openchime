#!/usr/bin/env bash
# Assemble openchimed-<version>-linux-<arch>.tar.gz from an already-built binary.
#
# This is the channel for everyone apt and dnf do not reach: Arch, Alpine (glibc
# variants), NixOS, SUSE, and -- the case that actually motivated it -- an
# air-gapped operator. ARCH-20 tells an operator wanting zero
# dependency on the project to "build from source"; this tarball is the same
# binary for one who has no compiler on the box, or wants no build.
#
#   build_tarball.sh <version> <arch> <binary> [outdir]
set -euo pipefail

VERSION="${1:?usage: build_tarball.sh <version> <arch> <binary> [outdir]}"
ARCH="${2:?missing arch (amd64|arm64)}"
BINARY="${3:?missing path to the built openchimed}"
OUTDIR="${4:-dist}"

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MBEDTLS_DIR="${MBEDTLS_DIR:-${root}/build/deps/mbedtls-3.6.7}"

[ -x "$BINARY" ] || { echo "build_tarball.sh: $BINARY is not an executable" >&2; exit 1; }

name="openchimed-${VERSION}-linux-${ARCH}"
stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
chmod 0755 "$stage"
dir="$stage/$name"
mkdir -p "$dir"

install -m 0755 "$BINARY"                                   "$dir/openchimed"
# Read-aloud's data in tts/ beside the binary: an extracted tarball runs with
# read-aloud as it stands, because the daemon looks beside itself when nothing is
# installed.
TTS="$(dirname "$BINARY")/tts"
[ -f "$TTS/manifest" ] && cp -r "$TTS" "$dir/tts"
# And voice input's recognizer data in stt/, for the same reason.
STT="$(dirname "$BINARY")/stt"
[ -f "$STT/manifest" ] && cp -r "$STT" "$dir/stt"
# And the font PDFs are drawn with in pdf/ (docs/details/IMAGE-PREVIEWS.md §3).
PDF="$(dirname "$BINARY")/pdf"
[ -f "$PDF/noto_sans_cjk_jp.otf" ] && cp -r "$PDF" "$dir/pdf"
# And the web client the daemon serves (docs/details/WEB.md), the same way: a daemon
# always serves the client built with it.
WEB="$(dirname "$BINARY")/web"
[ -f "$WEB/openchime.wasm" ] && cp -r "$WEB" "$dir/web"
install -m 0644 "$root/tools/packaging/debian/openchimed.service" "$dir/openchimed.service"
install -m 0600 "$root/tools/packaging/openchimed.env"            "$dir/openchimed.env"
# The licence file (tools/packaging/licenses.sh) is assembled from the vendored
# sources, which exist only where the build ran. A candidate's tree carries it
# assembled, beside the binary, so the release can package without them.
copyright_into() {
  if [ -f "$(dirname "$BINARY")/copyright" ]; then cp "$(dirname "$BINARY")/copyright" "$1"
  else "$root/tools/packaging/licenses.sh" "$MBEDTLS_DIR" > "$1"; fi
}
copyright_into "$dir/COPYRIGHT"
chmod 0644 "$dir/COPYRIGHT"

cat > "$dir/install.sh" <<'INSTALL'
#!/bin/sh
# Install openchimed from this tarball. Run as root.
#
# Does what the .deb and .rpm do, minus the package database: places the binary,
# the unit and the config, then enables the service. An existing config file is
# never overwritten -- that is the one file you are expected to have edited.
set -eu

[ "$(id -u)" = 0 ] || { echo "install.sh: run as root" >&2; exit 1; }
cd "$(dirname "$0")"

install -D -m 0755 openchimed         /usr/bin/openchimed
if [ -d tts ]; then
    mkdir -p /usr/share/openchime
    rm -rf /usr/share/openchime/tts
    cp -r tts /usr/share/openchime/tts
fi
if [ -d stt ]; then
    mkdir -p /usr/share/openchime
    rm -rf /usr/share/openchime/stt
    cp -r stt /usr/share/openchime/stt
fi
if [ -d pdf ]; then
    mkdir -p /usr/share/openchime
    rm -rf /usr/share/openchime/pdf
    cp -r pdf /usr/share/openchime/pdf
fi
if [ -d web ]; then
    mkdir -p /usr/share/openchime
    rm -rf /usr/share/openchime/web
    cp -r web /usr/share/openchime/web
fi
install -D -m 0644 openchimed.service /lib/systemd/system/openchimed.service
install -D -m 0644 COPYRIGHT          /usr/share/doc/openchimed/copyright

if [ -f /etc/openchime/openchimed.env ]; then
    echo "install.sh: keeping your /etc/openchime/openchimed.env"
    echo "install.sh: the new default is alongside it as openchimed.env.new"
    chmod 0600 /etc/openchime/openchimed.env   # it holds secrets; systemd (root) reads it
    install -D -m 0600 openchimed.env /etc/openchime/openchimed.env.new
else
    install -D -m 0600 openchimed.env /etc/openchime/openchimed.env
fi

if [ -d /run/systemd/system ]; then
    systemctl daemon-reload
    systemctl enable --now openchimed.service
    echo
    echo "openchimed is running. The first-run owner setup token:"
    echo "  journalctl -u openchimed | grep -i 'setup token'"
else
    echo "install.sh: systemd not detected; start /usr/bin/openchimed yourself."
    echo "install.sh: it reads its configuration from the environment (CONFIG.md)."
fi
INSTALL
chmod 0755 "$dir/install.sh"

# The build id the binary carries, for the README: OC_BUILD_ID when the caller
# knows it (the release does; a cross-built binary cannot be asked), else the
# binary's own answer.
build="${OC_BUILD_ID:-$("$BINARY" --version 2>/dev/null | awk '{print $2}')}"
[ -n "$build" ] || build=unknown
cat > "$dir/README" <<EOF
OpenChime daemon release ${VERSION} (linux-${ARCH}), build ${build}

  sudo ./install.sh

Requires glibc 2.39 or newer. Everything else -- including TLS and SQLite --
is statically linked, read-aloud's voice data is in tts/ and voice input's
recognizer in stt/ beside the binary, and a font for PDFs in pdf/, so there is nothing further to fetch. That makes this the
offline install: no package repository, no network.

  Configuration   /etc/openchime/openchimed.env   (every variable: docs/details/CONFIG.md)
  State           /var/lib/openchime/
  Logs            journalctl -u openchimed

To remove: systemctl disable --now openchimed, then delete /usr/bin/openchimed
and /lib/systemd/system/openchimed.service. /var/lib/openchime holds your
messages -- the daemon has no backup component by design, so that file may be
your only copy. Delete it deliberately or not at all.

Verify this archive against the .sha256 published beside it.
EOF

mkdir -p "$OUTDIR"
out="${OUTDIR}/${name}.tar.gz"
# Deterministic: fixed owner, sorted order, and a fixed mtime rather than
# "now", so packaging the same build again produces the same bytes.
tar --sort=name --owner=root:0 --group=root:0 --mtime="@0" \
    -czf "$out" -C "$stage" "$name"

( cd "$OUTDIR" && sha256sum "$(basename "$out")" > "$(basename "$out").sha256" )

echo "$out"
