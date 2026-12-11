#!/usr/bin/env bash
# tools/build/spell_words.sh OUT.txt LIST...
#
# Derives the words spellcheck knows (libs/octext/src/oct/spell.h) from SCOWL's
# final lists as published (external/scowl/final/, ISO-8859-1, one word a
# line, each list's size its file name's extension). Writes one line per word,
# in UTF-8 and lower case, each word once with the smallest size it is in,
# which is how common it is: the size's place among the seven (0 for 10, the
# commonest, to 6 for 60), then the word. Lines are sorted bytewise by word.
#
# Run by: the build.
# Needs: iconv, awk, sort, tr.
set -euo pipefail
[ $# -ge 2 ] || { echo "usage: tools/build/spell_words.sh OUT.txt LIST..." >&2; exit 2; }
out=$1
shift
export LC_ALL=C
tab=$(printf '\t')

for f in "$@"; do
    [ -r "$f" ] || { echo "spell_words.sh: cannot read $f" >&2; exit 1; }
    size=${f##*.}
    iconv -f ISO-8859-1 -t UTF-8 "$f" | tr -d '\r' | tr 'A-Z' 'a-z' | awk -v s="$size" 'NF { print $0 "\t" s }'
done | awk -F "$tab" '
    BEGIN { n = split("10 20 35 40 50 55 60", sz, " "); for (i = 1; i <= n; i++) place[sz[i]] = i - 1 }
    ($2 in place) && (!($1 in best) || place[$2] < best[$1]) { best[$1] = place[$2] }
    END { for (w in best) print w "\t" best[w] }' \
  | sort -t "$tab" -k1,1 | awk -F "$tab" '{ print $2 $1 }' > "$out"
