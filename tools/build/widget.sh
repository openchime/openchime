#!/usr/bin/env bash
# tools/build/widget.sh OUT_DIR
#
# The web widget a website embeds (docs/details/WEB-WIDGET.md), from
# libs/openchimed/data/widget/: OUT_DIR/widget.js, the bubble; panel.js and
# panel.css, what it loads when pressed; licenses.txt, the notices of the
# packages in them. The daemon serves the panel's two under names carrying the
# first 16 hex digits of their SHA-256 (ocd/webapp.h), which the bubble is
# told here. Stops when the bubble is over 6,000 bytes gzipped, or the panel's
# two together over 150,000: what a visitor downloads is held to that.
#
# Needs: sed, gzip, sha256sum; tools/build/widget_deps.sh has run.
# Run by: make, through tools/make/programs.mk.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=${1:?usage: tools/build/widget.sh OUT_DIR}
src=libs/openchimed/data/widget
deps=build/deps/widget/node_modules
mkdir -p "$out"
bundle() {
  NODE_PATH=$deps "$deps/@esbuild/linux-x64/bin/esbuild" "$@" --bundle --minify --target=es2020 --legal-comments=none --log-level=warning
}
packed() { cat "$@" | gzip -9 -n | wc -c; }
name() { printf '%s.%s.%s' "${1%.*}" "$(sha256sum "$out/$1" | cut -c1-16)" "${1##*.}"; }

bundle "$src/panel.jsx" --format=esm "--define:process.env.NODE_ENV=\"production\"" \
  "--banner:js=/* OpenChime's chat. The packages in it and their licences: licenses.txt, beside this file. */" --outfile="$out/panel.js"
# Cloudscape's styles are written for a page of its own: what it puts on the
# page's body goes on the widget's host, which holds the shadow root they are in.
sed -i -e 's/\(^\|[},]\)body\[data-awsui-focus-visible=true\] /\1:host([data-awsui-focus-visible=true]) /g' \
  -e 's/\(^\|[},]\)body{/\1:host{/g' "$out/panel.css"
if grep -qE '(^|[},])(body|html|:root)[^{},]*[{,]' "$out/panel.css"; then
  echo "widget.sh: a style in panel.css is still for the page itself" >&2; exit 1
fi
bundle "$src/widget.js" "--define:PANEL_JS=\"$(name panel.js)\"" "--define:PANEL_CSS=\"$(name panel.css)\"" --outfile="$out/widget.js"

while read -r _ package version; do
  case "$package" in @esbuild/*) continue ;; esac
  printf '==== %s %s ====\n\n' "$package" "$version"
  for f in "$deps/$package"/LICENSE* "$deps/$package"/NOTICE* "$deps/$package"/THIRD-PARTY-LICENSES*; do
    if [ -f "$f" ]; then cat "$f"; printf '\n'; fi
  done
done < tools/build/widget_deps.sha512 > "$out/licenses.txt"

small=$(packed "$out/widget.js")
large=$(( $(packed "$out/panel.js") + $(packed "$out/panel.css") ))
echo "widget.sh: the bubble is $small bytes gzipped, the panel $large"
[ "$small" -le 6000 ] || { echo "widget.sh: the bubble is over 6,000 bytes gzipped" >&2; exit 1; }
[ "$large" -le 150000 ] || { echo "widget.sh: the panel is over 150,000 bytes gzipped" >&2; exit 1; }
