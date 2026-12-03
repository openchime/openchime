#!/usr/bin/env bash
# tools/nightly/file_findings.sh [--now <seconds since 1970>]
#
# Files what the nightly run found (docs/details/CONTRIBUTING.md, "Security"):
#
#   1. downloads the newest nightly-sealed-<job> and nightly-history-<job>
#      artifacts of the public repository's nightly run (a <harness>.age and a
#      <harness>.jsonl for each harness, or threads and memory);
#   2. unseals each with the private key (NIGHTLY_AGE_KEY, the identity's text);
#   3. groups the findings into bugs: one bug is one harness and the top three
#      frames of its sanitizer report, its signature the SHA-256 of those;
#   4. for each signature not already in one of the repository's security
#      advisories (draft or published), opens an issue titled "Security issue",
#      labelled security and needs-grooming, whose title and body name nothing
#      about it, and then a draft security advisory whose description starts
#      with the issue's OC-<n> and holds the signature, the harness, the
#      commit, the sanitizer report and the input (base64). The link between
#      the two is in the advisory alone.
#   5. fails, naming the age, when the newest history record is more than two
#      days older than --now (default: the clock), so a nightly run that has
#      stopped is noticed through the failed run's mail.
#
# NIGHTLY_REPO is the public repository (default openchime/openchime). AGE
# replaces `age` on PATH. It talks to GitHub through gh, with a token that can
# read the repository's artifacts and write its issues and advisories
# (GH_TOKEN).
#
# Needs: gh, age, jq, unzip, GNU awk and tar.
# Run by: .github/workflows/nightly-findings.yml (the private repository).
set -euo pipefail
cd "$(dirname "$0")/../.."
now=$(date +%s)
while [ $# -gt 0 ]; do
    case "$1" in
        --now) now=${2:?--now takes seconds since 1970}; shift 2 ;;
        *) echo "usage: tools/nightly/file_findings.sh [--now <seconds>]" >&2; exit 2 ;;
    esac
done
: "${NIGHTLY_AGE_KEY:?NIGHTLY_AGE_KEY holds the private key}"
repo=${NIGHTLY_REPO:-openchime/openchime}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
umask 077
printf '%s\n' "$NIGHTLY_AGE_KEY" > "$tmp/identity"

export LC_ALL=C
shopt -s nullglob
unseal="$(pwd)/tools/nightly/unseal.sh"

# gh api <arguments>, its answer into <file>; what is on stdin is passed on.
gh_api() {  # <file> <gh api arguments...>
    local out=$1
    shift
    gh api "$@" > "$out" 2> "$tmp/gh.err" || {
        echo "file_findings: gh api $1 failed: $(cat "$tmp/gh.err")" >&2
        exit 1
    }
}

# 1. The newest artifact of each name: "<name> <id>" a line, by name; of two
#    as new as each other, the one GitHub lists first.
gh_api "$tmp/artifacts.json" "repos/$repo/actions/artifacts?per_page=100"
jq -r '[ .artifacts[] | select(.expired | not)
         | select(.name | startswith("nightly-sealed-") or startswith("nightly-history-")) ]
       | group_by(.name) | map(reverse | max_by(.created_at)) | .[] | "\(.name) \(.id)"' \
    "$tmp/artifacts.json" > "$tmp/newest"
fetch() {  # <artifact id> <directory to unpack into>
    gh_api "$tmp/$1.zip" "repos/$repo/actions/artifacts/$1/zip"
    mkdir -p "$2"
    unzip -q -o "$tmp/$1.zip" -d "$2"
}

# The history: the newest record's time, and each harness's newest commit
# ("<harness> <commit>" a line). A line that is not a record is passed over.
: > "$tmp/records"
while read -r name id; do
    case "$name" in nightly-history-*) ;; *) continue ;; esac
    fetch "$id" "$tmp/history/$name"
    for f in "$tmp/history/$name"/*; do
        [ -f "$f" ] && cat "$f" >> "$tmp/records"
    done
done < "$tmp/newest"
jq -Rn '[ inputs | fromjson? | select(type == "object") ] as $r
        | { latest: ([ $r[] | (.time // 0) | floor ] | max // 0),
            commits: (reduce $r[] as $x ({};
                ($x.harness // "") as $h | (($x.time // 0) | floor) as $t
                | if $h != "" and $t >= (.[$h].time // 0) then .[$h] = { time: $t, commit: ($x.commit // "") } else . end)) }' \
    "$tmp/records" > "$tmp/history.json"
latest=$(jq -r '.latest' "$tmp/history.json")

# 2. Unseal: <harness>.age (tools/nightly/seal.sh) into found/<harness>/.
found="$tmp/found"
mkdir -p "$found"
while read -r name id; do
    case "$name" in nightly-sealed-*) ;; *) continue ;; esac
    fetch "$id" "$tmp/sealed/$name"
    for f in "$tmp/sealed/$name"/*.age; do
        h=${f##*/}
        "$unseal" "$f" "$tmp/identity" "$found/${h%.age}"
    done
done < "$tmp/newest"

# 3. Group: each input with its report, the report's top three frames. A bug
#    is bugs/<signature>/: harness, name, report and input, of the first input
#    that has that signature.
# <report file>: its frames 0, 1 and 2, the first of each, a line each with
# no newline after the last.
frames() {
    awk '
        !full && match($0, /^[ \t\v\f\r]*#[0-2] 0x[0-9a-f]+ in [^ \t\v\f\r]+/) {
            s = substr($0, RSTART, RLENGTH)
            sub(/^[ \t\v\f\r]*#/, "", s)
            k = substr(s, 1, 1)
            sub(/^. 0x[0-9a-f]+ in /, "", s)
            if (!(k in f)) { f[k] = s; n++ }
            if (n == 3) full = 1
        }
        END {
            sep = ""
            for (k = 0; k <= 2; k++) if ((k "") in f) { printf "%s%s", sep, f[k ""]; sep = "\n" }
        }' "$1"
}
bug() {  # <harness> <name> <report file> <input file, or nothing>
    local sig
    sig=$({ printf '%s\n' "$1"; frames "$3"; } | sha256sum | cut -d' ' -f1)
    [ ! -d "$tmp/bugs/$sig" ] || return 0
    mkdir -p "$tmp/bugs/$sig"
    printf '%s' "$1" > "$tmp/bugs/$sig/harness"
    printf '%s' "$2" > "$tmp/bugs/$sig/name"
    cp "$3" "$tmp/bugs/$sig/report"
    if [ -n "${4:-}" ]; then cp "$4" "$tmp/bugs/$sig/input"; else : > "$tmp/bugs/$sig/input"; fi
}
mkdir -p "$tmp/bugs"
: > "$tmp/empty"
for d in "$found"/*/; do
    d=${d%/}
    h=${d##*/}
    # Each report in the log ends with the line naming the input it wrote: the
    # 200 lines up to and with that line are that input's report.
    rm -rf "$tmp/reports"
    mkdir -p "$tmp/reports"
    if [ -f "$d/run.log" ]; then
        awk -v dir="$tmp/reports" '
            { chunk[++n] = $0 }
            match($0, /Test unit written to [^ \t\v\f\r]+/) {
                name = substr($0, RSTART + 21, RLENGTH - 21)
                sub(/.*\//, "", name)
                file = dir "/" name
                first = n > 200 ? n - 199 : 1
                text = chunk[first]
                for (i = first + 1; i <= n; i++) text = text "\n" chunk[i]
                printf "%s", text > file
                close(file)
                n = 0
            }' "$d/run.log"
    fi
    if { [ "$h" = threads ] || [ "$h" = memory ]; } && [ -f "$d/report.txt" ]; then
        bug "$h" report.txt "$d/report.txt" ""
    else
        for f in "$d"/*; do
            name=${f##*/}
            [ -f "$f" ] || continue
            [[ $name =~ ^(replay-)?(crash|timeout|oom|leak|slow-unit)- ]] || continue
            if [ -f "$tmp/reports/$name" ]; then report="$tmp/reports/$name"; else report="$tmp/empty"; fi
            bug "$h" "$name" "$report" "$f"
        done
    fi
done

# 4. File the new ones.
gh_api "$tmp/advisories.json" "repos/$repo/security-advisories?per_page=100"
jq -r '.[] | .description // ""' "$tmp/advisories.json" | { grep -oE 'Signature: [0-9a-f]{64}' || true; } |
    cut -d' ' -f2 > "$tmp/known"
bugs=0
filed=0
for b in "$tmp/bugs"/*/; do
    b=${b%/}
    sig=${b##*/}
    bugs=$((bugs + 1))
    if grep -qxF -- "$sig" "$tmp/known"; then continue; fi
    jq -cn '{ title: "Security issue", body: "Details are held privately until the fix ships.",
              labels: ["security", "needs-grooming"] }' |
        gh_api "$tmp/issue.json" -X POST "repos/$repo/issues" --input -
    n=$(jq -er '.number' "$tmp/issue.json")
    h=$(cat "$b/harness")
    tail -c 20000 "$b/report" > "$tmp/report.tail"
    base64 -w 0 "$b/input" > "$tmp/input.b64"
    jq -cn --arg n "$n" --arg sig "$sig" --arg harness "$h" --arg name "$(cat "$b/name")" \
          --arg commit "$(jq -r --arg h "$h" 'if .commits | has($h) then .commits[$h].commit else "unknown" end' "$tmp/history.json")" \
          --rawfile report "$tmp/report.tail" --rawfile input "$tmp/input.b64" '
        { summary: "OC-\($n)",
          description: ("OC-\($n)\n\nSignature: \($sig)\nHarness: \($harness)\nCommit: \($commit)\n"
                        + "Input file: \($name)\n\n"
                        + "Sanitizer report:\n```\n\($report)\n```\n\n"
                        + "Input (base64):\n```\n\($input)\n```\n"),
          vulnerabilities: [ { package: { ecosystem: "other", name: "openchime" } } ] }' |
        gh_api "$tmp/advisory.json" -X POST "repos/$repo/security-advisories" --input -
    filed=$((filed + 1))
done
echo "file_findings: $bugs bug(s) found, $filed newly filed"

# 5. Staleness, from the history read above.
if [ "$latest" = 0 ]; then
    echo "file_findings: the newest nightly record is missing: the nightly run has stopped" >&2
    exit 1
fi
if [ $((now - latest)) -gt 172800 ]; then
    days=$(awk -v s="$((now - latest))" 'BEGIN { printf "%.1f", s / 86400 }')
    echo "file_findings: the newest nightly record is $days days old: the nightly run has stopped" >&2
    exit 1
fi
