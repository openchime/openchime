#!/usr/bin/env bash
# build_windows.sh <version> <bindir> <outdir>
#
# The Windows client's two packages, built on Linux from the binaries the
# Linux build cross-compiled (make build): the NSIS installer, the download
# channel (tools/packaging/windows/openchime.nsi, makensis), and the MSIX, the Store
# channel (tools/packaging/windows/msix/, makemsix). <version> is the release number
# (0 in the release-candidate); <bindir> holds openchime.exe and openchime-tui.exe.
# Signing is the release's (tools/release/sign_windows.sh).
#
# Needs makensis (apt: nsis), and what tools/build/makemsix.sh and
# nsis_plugins.sh need on first use.
set -euo pipefail
version=${1:?usage: build_windows.sh <version> <bindir> <outdir>}
bindir=${2:?usage: build_windows.sh <version> <bindir> <outdir>}
outdir=${3:?usage: build_windows.sh <version> <bindir> <outdir>}
cd "$(dirname "$0")/../.."
command -v makensis >/dev/null || { echo "build_windows.sh: needs makensis (apt: nsis)" >&2; exit 1; }
for f in openchime.exe openchime-tui.exe; do
  [ -f "$bindir/$f" ] || { echo "build_windows.sh: $bindir/$f is missing (make build)" >&2; exit 1; }
done
tools/build/nsis_plugins.sh
tools/build/makemsix.sh
mkdir -p "$outdir"

# -NOCD: makensis otherwise changes into the script's directory, and every
# path given here is from the repository root.
makensis -V2 -NOCD -DVERSION="$version" -DBINDIR="$bindir" -DOUTDIR="$outdir" \
  -DPLUGINDIR=build/deps/nsis-plugins -DSRCDIR=. tools/packaging/windows/openchime.nsi

# The MSIX: the manifest and its assets, the two binaries under bin/, and the
# release number in the package version (1.0.<release>.0, as the installer).
# There is no resources.pri: the manifest names its strings literally, and
# Windows uses the unqualified tile images at every scale.
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
cp -r tools/packaging/windows/msix/. "$stage/"
mkdir -p "$stage/bin"
cp "$bindir/openchime.exe" "$bindir/openchime-tui.exe" "$stage/bin/"
sed -i "s/Version=\"1\.0\.0\.0\"/Version=\"1.0.${version}.0\"/" "$stage/AppxManifest.xml"
grep -q "Version=\"1.0.${version}.0\"" "$stage/AppxManifest.xml" \
  || { echo "build_windows.sh: the manifest's version was not set" >&2; exit 1; }
mm=$(tools/build/makemsix.sh --dir)
LD_LIBRARY_PATH="$mm/lib" "$mm/bin/makemsix" pack -d "$stage" -p "$outdir/openchime-${version}.msix"
ls -la "$outdir"
