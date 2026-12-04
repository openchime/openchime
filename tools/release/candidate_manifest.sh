#!/usr/bin/env bash
# The candidate's manifest: what a release-candidate run built,
# signed, so a release-candidate and a release can take exactly those files
# and nothing else.
#
#   candidate_manifest.sh write  <dir> <build-id> <sha> <run-number> <run-id> [name=digest ...]
#   candidate_manifest.sh sign   <dir>            # with the imported REPO_SIGNING_KEY
#   candidate_manifest.sh verify <dir> [build-id] # signature, then every file's sha256
#
# `write` lists every regular file under <dir> (the manifest and its signature
# aside) with its sha256 and size, and the images the candidate pushed, as
# name=digest pairs. `verify` refuses a manifest whose signature does not
# check, whose build id is not the one asked for, or whose files are missing
# or changed. One script for both ends, so the build and the release cannot
# drift in what they call a candidate.
#
# Needs: jq, sha256sum, gpg.
set -euo pipefail
verb="${1:-}"; dir="${2:-}"
[ -n "$verb" ] && [ -d "$dir" ] || { echo "usage: candidate_manifest.sh write|sign|verify <dir> ..." >&2; exit 2; }
M="$dir/manifest.json"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Every file under <dir> but the manifest and its signature, NUL-separated,
# each relative to <dir>.
files_of() {
    (cd "$dir" && find . ! -type d ! -path ./manifest.json ! -path ./manifest.json.asc -print0)
}

case "$verb" in
  write)
    id="${3:?build-id}"; sha="${4:?sha}"; run="${5:?run-number}"; rid="${6:?run-id}"; shift 6
    # One line a file: its path, its sha256 and its size, tab-separated.
    while IFS= read -r -d '' p; do
        [ -f "$dir/$p" ] || continue
        printf '%s\t%s\t%s\n' "${p#./}" "$(sha256sum "$dir/$p" | cut -d' ' -f1)" "$(stat -L -c %s "$dir/$p")"
    done < <(files_of) > "$tmp/files"
    jq -n -S --rawfile files "$tmp/files" --arg id "$id" --arg sha "$sha" --argjson run "$run" --argjson rid "$rid" \
        --arg created "$(date -u +%Y-%m-%dT%H:%M:%SZ)" '
        { build_id: $id, sha: $sha, run_number: $run, run_id: $rid, created: $created,
          files: ([ $files | split("\n")[] | select(length > 0) | split("\t")
                    | { path: .[0], sha256: .[1], size: (.[2] | tonumber) } ] | sort_by(.path)),
          images: ($ARGS.positional | map(index("=") as $i | { key: .[:$i], value: .[$i + 1:] }) | from_entries) }' \
        --args "$@" > "$tmp/manifest.json"
    mv "$tmp/manifest.json" "$M"
    echo "manifest: build $id ($sha), run $run, $(jq '.files | length' "$M") files, $(jq '.images | length' "$M") images"
    ;;
  sign)
    [ -f "$M" ] || { echo "candidate_manifest: no $M" >&2; exit 1; }
    rm -f "$M.asc"
    gpg --batch --yes --detach-sign --armor -o "$M.asc" "$M"
    echo "manifest: signed"
    ;;
  verify)
    want="${3:-}"
    [ -f "$M" ] && [ -f "$M.asc" ] || { echo "candidate_manifest: $dir has no signed manifest" >&2; exit 1; }
    gpg --batch --verify "$M.asc" "$M" 2>/dev/null || { echo "candidate_manifest: the manifest's signature does not check" >&2; exit 1; }
    got=$(jq -er '.build_id' "$M")
    if [ -n "$want" ] && [ "$got" != "$want" ]; then
        echo "candidate_manifest: the manifest is for build $got, not $want" >&2
        exit 1
    fi
    bad=0
    jq -r '.files[] | "\(.path)\t\(.sha256)\t\(.size)"' "$M" > "$tmp/files"
    while IFS=$'\t' read -r path sum size; do
        p="$dir/$path"
        if [ ! -f "$p" ]; then
            echo "candidate_manifest: missing $path" >&2
            bad=$((bad + 1))
            continue
        fi
        if [ "$(sha256sum "$p" | cut -d' ' -f1)" != "$sum" ] || [ "$(stat -L -c %s "$p")" != "$size" ]; then
            echo "candidate_manifest: $path differs from the manifest" >&2
            bad=$((bad + 1))
        fi
    done < "$tmp/files"
    cut -f1 "$tmp/files" > "$tmp/listed"
    while IFS= read -r -d '' p; do
        if ! grep -qxF -- "${p#./}" "$tmp/listed"; then
            echo "candidate_manifest: ${p#./} is not in the manifest" >&2
            bad=$((bad + 1))
        fi
    done < <(files_of)
    [ "$bad" = 0 ] || exit 1
    echo "manifest: build $got ($(jq -r '.sha' "$M")), run $(jq -r '.run_number' "$M"): $(jq '.files | length' "$M") files verified"
    ;;
  *) echo "candidate_manifest: unknown verb $verb" >&2; exit 2 ;;
esac
