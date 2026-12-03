#!/usr/bin/env bash
# tools/dist/windows.sh <bindir> <dist> <version> [build-num] [build-id]
#
# The Windows client as it ships. Both binaries are 64-bit x86 PEs (static, so
# nothing downstream chains a redistributable), and with a build number and a
# build id given their version resources name the build: FileVersion
# 1.0.<build-num>.0, ProductVersion "build <build-id>". The installer is a
# PE at 1.0.<version>.0, 32-bit or 64-bit (NSIS builds on a 32-bit stub), and
# the MSIX holds its manifest, block map, content types and both binaries, its
# Identity at 1.0.<version>.0. Read on Linux;
# whether they install is checked on Windows (docs/details/TESTING.md §4).
#
# Needs: od, strings and unzip (tools/dist/windows_files.sh);
# <bindir>/openchime.exe and openchime-tui.exe, and the installer and MSIX in
# <dist> (tools/packaging/build_windows.sh).
# Run by: make dist PART=windows, which passes OC_BUILD_NUM and OC_BUILD_ID.
. "$(dirname "$0")/../common.sh"
bindir=${1:?usage: windows.sh <bindir> <dist> <version> [build-num] [build-id]} dist=${2:?} version=${3:?}
num=${4:-} id=${5:-}
files=tools/dist/windows_files.sh
fv=${num:+1.0.${num}.0}
pv=${id:+build ${id}}
for f in openchime.exe openchime-tui.exe; do
    have "$bindir/$f" "make dist PART=windows builds it"
    "$files" pe "$bindir/$f" "$fv" "$pv" || fail "$bindir/$f"
done
setup="$dist/openchime-${version}-windows-x64-setup.exe"
pkg="$dist/openchime-${version}.msix"
have "$setup" "tools/packaging/build_windows.sh makes it"
have "$pkg" "tools/packaging/build_windows.sh makes it"
"$files" installer "$setup" "1.0.${version}.0" || fail "$setup"
"$files" msix "$pkg" "1.0.${version}.0" || fail "$pkg"
ok "the binaries, the installer and the MSIX are what ships"
