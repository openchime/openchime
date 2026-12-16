#!/usr/bin/env bash
# The web widget's packages (docs/details/WEB-WIDGET.md), pinned by
# tools/build/widget_deps.sha512 -- each line a package's SHA-512, as the npm
# registry publishes it, its name and its version -- into
# build/deps/widget/node_modules/. esbuild, which bundles them, is one, a
# program of its own: no package manager runs, and no package's scripts do.
# About 15 MB, once, and again when the list changes.
#
# Needs: curl, sha512sum, tar.
# Run by: make, through tools/make/deps.mk.
set -euo pipefail
cd "$(dirname "$0")/../.."
list=tools/build/widget_deps.sha512
dest=build/deps/widget
if cmp -s "$list" "$dest/.fetched"; then
  touch "$dest/.fetched"
  echo "widget_deps.sh: up to date: $dest"
  exit 0
fi
rm -rf "$dest"
mkdir -p "$dest"
while read -r sum name version; do
  echo "widget_deps.sh: fetching $name $version"
  tgz="$dest/package.tgz"
  curl -fsSL --retry 3 -o "$tgz" "https://registry.npmjs.org/$name/-/${name##*/}-$version.tgz"
  echo "$sum  $tgz" | sha512sum -c --quiet - || { echo "widget_deps.sh: $name $version does not match its pin" >&2; exit 1; }
  mkdir -p "$dest/node_modules/$name"
  tar -xzf "$tgz" -C "$dest/node_modules/$name" --strip-components=1
  rm "$tgz"
done < "$list"
cp "$list" "$dest/.fetched"
