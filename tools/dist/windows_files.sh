#!/usr/bin/env bash
# What tools/dist/windows.sh reads in the Windows packages.
#
#   windows_files.sh pe <file> [file-version] [product-version]
#       The file is a 64-bit x86 PE (PE32+, AMD64); with a version given, its
#       version resource's FileVersion (and ProductVersion) are those.
#   windows_files.sh installer <file> <file-version>
#       As pe, but a 32-bit x86 PE passes too: NSIS builds its installers on
#       a 32-bit stub, which runs on every 64-bit Windows.
#   windows_files.sh msix <package> <version>
#       The package is an MSIX: a ZIP holding its manifest, block map, content
#       types and both binaries, its Identity at <version>.
#
# Prints what it found; exits 1 on the first difference.
# Run by: tools/dist/windows.sh.
# Needs: od, strings (binutils), unzip.
set -euo pipefail
die() { echo "$*" >&2; exit 1; }

# <file> <offset> <count>: that many bytes there, read as one little-endian number.
le() {
    local n=0 m=1 b
    for b in $(od -An -v -tu1 -j"$2" -N"$3" "$1"); do
        n=$((n + b * m))
        m=$((m * 256))
    done
    echo "$n"
}

# <file> <key>: the string the version resource holds under <key>. A resource's
# strings are UTF-16, and a value follows its key.
vstring() {
    strings -e l "$1" | awk -v key="$2" '
        want { print; want = 0; done = 1 }
        !done && $0 == key { want = 1 }'
}

# <file> <kinds, |-separated> [file-version] [product-version]
pe() {
    local path=$1 kinds=$2 file_version=${3:-} product_version=${4:-}
    local at machine magic kind="" fv pv
    [ -r "$path" ] || die "$path cannot be read"
    [ "$(od -An -c -N2 "$path" | tr -d ' ')" = MZ ] || die "$path is not a PE"
    at=$(le "$path" 60 4)                                   # e_lfanew
    [ "$(le "$path" "$at" 4)" = 17744 ] || die "$path is not a PE"      # "PE\0\0"
    machine=$(le "$path" $((at + 4)) 2)
    magic=$(le "$path" $((at + 24)) 2)
    if [ "$magic" = 523 ] && [ "$machine" = 34404 ]; then               # 0x20B, 0x8664
        kind="PE32+ AMD64"
    elif [ "$magic" = 267 ] && [ "$machine" = 332 ]; then               # 0x10B, 0x014C
        kind="PE32 I386"
    fi
    case "|$kinds|" in
        *"|${kind:-none}|"*) ;;
        *) die "$path is not a ${kinds//|/ or } PE" ;;
    esac
    fv=$(vstring "$path" FileVersion)
    pv=$(vstring "$path" ProductVersion)
    echo "$path: $kind, FileVersion '$fv', ProductVersion '$pv'"
    if [ -n "$file_version" ] && [ "$fv" != "$file_version" ]; then
        die "$path reports FileVersion '$fv', expected '$file_version'"
    fi
    if [ -n "$product_version" ] && [ "$pv" != "$product_version" ]; then
        die "$path reports ProductVersion '$pv', expected '$product_version'"
    fi
}

# <package> <version>
msix() {
    local path=$1 version=$2 names missing="" n got
    names=$(unzip -Z1 "$path") || die "$path is not a ZIP"
    for n in AppxManifest.xml AppxBlockMap.xml '[Content_Types].xml' bin/openchime.exe bin/openchime-tui.exe; do
        grep -qxF -- "$n" <<< "$names" || missing="$missing $n"
    done
    [ -z "$missing" ] || die "$path lacks$missing"
    got=$(unzip -p "$path" AppxManifest.xml | tr '\r\n' '  ' | { grep -o '<Identity[[:space:]][^>]*>' || true; } |
          awk 'NR == 1' | sed -n 's/.*[[:space:]]Version="\([^"]*\)".*/\1/p')
    echo "$path: $(wc -l <<< "$names") entries, Identity Version '$got'"
    [ "$got" = "$version" ] || die "$path's Identity Version is '$got', expected '$version'"
}

case "${1:-}" in
    pe)        pe "${2:?file}" "PE32+ AMD64" "${3:-}" "${4:-}" ;;
    installer) pe "${2:?file}" "PE32+ AMD64|PE32 I386" "${3:?file-version}" ;;
    msix)      msix "${2:?package}" "${3:?version}" ;;
    *)         die "usage: windows_files.sh pe <file> [file-version] [product-version] | installer <file> <file-version> | msix <package> <version>" ;;
esac
