#!/bin/sh
# The glyph names pdfkit knows, as C, from Adobe's lists (agl-aglfn's glyphlist.txt and
# zapfdingbats.txt, docs/details/VENDORS.md) and the Core 14 metrics of the two fonts
# that are symbols:
#   tools/gen/pdfnames.sh <glyphlist.txt> <zapfdingbats.txt> <Symbol.afm> <ZapfDingbats.afm> > libs/pdfkit/src/pk/pdfkit.glyphs.c
set -e
cat <<'C'
/* Adobe's glyph names and what they are in Unicode (agl-aglfn, BSD-3-Clause), in order;
 * and Symbol's and ZapfDingbats's own encodings and widths (the Core 14 metrics). Written
 * by tools/gen/pdfnames.sh. */
#include "pk/pdfkit.names.h"

const struct pk_agl pk_agl[] = {
C
cat "$1" "$2" | tr -d '\r' | grep -v '^#' | awk -F'[; ]' 'NF >= 2 && length($2) == 4 { print $1, $2 }' | LC_ALL=C sort -u -k1,1 | awk '{ printf "    { \"%s\", 0x%s },\n", $1, $2 }'
echo '};'
echo 'const int pk_agl_n = (int)(sizeof pk_agl / sizeof pk_agl[0]);'
for f in "symbol $3" "dingbat $4"; do
  set -- $f
  echo; echo "const struct pk_afm pk_afm_$1[] = {"
  tr -d '\r' < "$2" | awk '$1 == "C" { printf "    { %d, %d, \"%s\" },\n", $2, $5, $8 }'
  echo '    { -2, 0, NULL }'; echo '};'
done
