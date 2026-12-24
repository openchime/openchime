#!/usr/bin/env bash
# Assemble openchimed_<version>_<arch>.deb from an already-built binary.
#
# dpkg-deb, not debhelper: this is one binary, one unit, one config file and
# three maintainer scripts. debhelper would add a build-dependency chain and a
# rules file to produce the same archive, and the repo's posture is a
# hand-written Makefile with no autotools (ARCH-35).
#
# It packages a binary rather than building one, deliberately. The release-candidate
# builds each architecture once against the oldest glibc it supports and packages that
# same binary as .deb, .rpm and .tar.gz -- so all three carry an identical
# artifact rather than three builds that merely came from the same source.
#
#   build_deb.sh <version> <arch> <binary> [outdir]
set -euo pipefail

VERSION="${1:?usage: build_deb.sh <version> <arch> <binary> [outdir]}"
ARCH="${2:?missing arch (amd64|arm64)}"
BINARY="${3:?missing path to the built openchimed}"
OUTDIR="${4:-dist}"

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MBEDTLS_DIR="${MBEDTLS_DIR:-${root}/build/deps/mbedtls-3.6.7}"

[ -x "$BINARY" ] || { echo "build_deb.sh: $BINARY is not an executable" >&2; exit 1; }
case "$ARCH" in amd64|arm64) ;; *) echo "build_deb.sh: unsupported arch $ARCH" >&2; exit 1 ;; esac

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
# mktemp -d gives 0700, and that mode lands on the archive's root entry -- which
# is `/` on the installing system. Every directory in the package must carry the
# mode it should have when unpacked, starting with this one.
chmod 0755 "$stage"

install -D -m 0755 "$BINARY"                                  "$stage/usr/bin/openchimed"
# Read-aloud's data, if it was built beside the binary: the voice model and the
# pronunciation data the daemon verifies against its manifest at startup. A build
# without read-aloud has none, and its package simply offers no read-aloud.
TTS="$(dirname "$BINARY")/tts"
if [ -f "$TTS/manifest" ]; then
  mkdir -p "$stage/usr/share/openchime"
  cp -r "$TTS" "$stage/usr/share/openchime/tts"
  find "$stage/usr/share/openchime/tts" -type d -exec chmod 0755 {} +
  find "$stage/usr/share/openchime/tts" -type f -exec chmod 0644 {} +
fi
# Voice input's recognizer data, the same way (ARCH-112).
STT="$(dirname "$BINARY")/stt"
if [ -f "$STT/manifest" ]; then
  mkdir -p "$stage/usr/share/openchime"
  cp -r "$STT" "$stage/usr/share/openchime/stt"
  find "$stage/usr/share/openchime/stt" -type d -exec chmod 0755 {} +
  find "$stage/usr/share/openchime/stt" -type f -exec chmod 0644 {} +
fi
# The font PDFs are drawn with (docs/details/IMAGE-PREVIEWS.md §3), the same way.
PDF="$(dirname "$BINARY")/pdf"
if [ -f "$PDF/noto_sans_cjk_jp.otf" ]; then
  mkdir -p "$stage/usr/share/openchime"
  cp -r "$PDF" "$stage/usr/share/openchime/pdf"
  find "$stage/usr/share/openchime/pdf" -type d -exec chmod 0755 {} +
  find "$stage/usr/share/openchime/pdf" -type f -exec chmod 0644 {} +
fi
# The web client the daemon serves (docs/details/WEB.md), the same way.
WEB="$(dirname "$BINARY")/web"
if [ -f "$WEB/openchime.wasm" ]; then
  mkdir -p "$stage/usr/share/openchime"
  cp -r "$WEB" "$stage/usr/share/openchime/web"
  find "$stage/usr/share/openchime/web" -type d -exec chmod 0755 {} +
  find "$stage/usr/share/openchime/web" -type f -exec chmod 0644 {} +
fi
install -D -m 0644 "$root/tools/packaging/debian/openchimed.service" "$stage/lib/systemd/system/openchimed.service"
# 0600: it holds secrets, and systemd (root) is what reads it, not the daemon.
install -D -m 0600 "$root/tools/packaging/openchimed.env"            "$stage/etc/openchime/openchimed.env"

# Attribution for the linked third-party components. Debian looks for this exact
# path, and a binary package without it is one that should not be published.
install -D -m 0644 /dev/null "$stage/usr/share/doc/openchimed/copyright"
# The licence file (tools/packaging/licenses.sh) is assembled from the vendored
# sources, which exist only where the build ran. A candidate's tree carries it
# assembled, beside the binary, so the release can package without them.
copyright_into() {
  if [ -f "$(dirname "$BINARY")/copyright" ]; then cp "$(dirname "$BINARY")/copyright" "$1"
  else "$root/tools/packaging/licenses.sh" "$MBEDTLS_DIR" > "$1"; fi
}
copyright_into "$stage/usr/share/doc/openchimed/copyright"

for s in postinst prerm postrm; do
  install -D -m 0755 "$root/tools/packaging/debian/$s" "$stage/DEBIAN/$s"
done

# Marks the env file as configuration, which is what makes dpkg preserve an
# operator's edits across an upgrade and prompt rather than overwrite.
printf '/etc/openchime/openchimed.env\n' > "$stage/DEBIAN/conffiles"
chmod 0644 "$stage/DEBIAN/conffiles"

# The newest glibc symbol version the binary needs is the least glibc it runs
# on, so apt refuses the package on an older system instead of installing a
# daemon that cannot start; readelf reads either architecture's ELF.
glibc=$(readelf --dyn-syms --wide "$BINARY" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -1)
[ -n "$glibc" ] || { echo "build_deb.sh: $BINARY needs no versioned glibc symbol: not the dynamically linked daemon" >&2; exit 1; }

# In kilobytes, as the field expects. Wrong here is cosmetic, but apt shows it
# to the operator before they agree to the install.
size_kb=$(du -ks "$stage" | cut -f1)

cat > "$stage/DEBIAN/control" <<EOF
Package: openchimed
Version: ${VERSION}
Section: net
Priority: optional
Architecture: ${ARCH}
Maintainer: Danny Heskett <dan@danheskett.com>
Installed-Size: ${size_kb}
Depends: libc6 (>= ${glibc#GLIBC_})
Homepage: https://openchime.io
Description: OpenChime chat daemon
 The OpenChime server: a single-binary chat daemon holding one tenant's
 messages in a local SQLite database, speaking a binary protocol over TLS
 with certificate pinning.
 .
 Self-hosted, it depends on no external service until you connect it to the
 OpenChime services and turn on the ones you want, each on its own: sign-in
 through central, mobile push delivery, invitation mail and certificates
 through central. Either way the daemon holds all message data locally.
 .
 Configuration is entirely by environment variable; the package ships an
 EnvironmentFile at /etc/openchime/openchimed.env.
EOF
chmod 0644 "$stage/DEBIAN/control"

# md5sums lets `dpkg --verify` and debsums detect a tampered or corrupted
# install. DEBIAN/ itself is metadata and is excluded.
( cd "$stage" && find . -type f ! -path './DEBIAN/*' -printf '%P\0' \
  | xargs -0 md5sum > DEBIAN/md5sums )
chmod 0644 "$stage/DEBIAN/md5sums"

mkdir -p "$OUTDIR"
out="${OUTDIR}/openchimed_${VERSION}_${ARCH}.deb"
# --root-owner-group so the archive records root:root regardless of who built
# it; without it a CI runner's uid ends up baked into the package.
dpkg-deb --build --root-owner-group "$stage" "$out" >/dev/null

echo "$out"
