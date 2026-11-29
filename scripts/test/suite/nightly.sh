#!/usr/bin/env bash
# scripts/test/suite/nightly.sh
#
# The nightly suite's scripts (scripts/nightly/, docs/details/TESTING.md, "The
# nightly suite"), run here against stand-ins: a harness that answers libFuzzer's
# flags as libFuzzer does and crashes on one input, a ThreadSanitizer binary
# that fails, a throwaway age key pair, temporary stores and a gh that answers
# from fixtures and records what it was asked. It shows:
#   1. fuzz.sh replays, fuzzes, keeps the grown corpus and one history line;
#      a crash's input and report land under findings/ and nowhere else; its
#      output carries neither the input nor a frame, is the same with and
#      without a crash but for the counts, and it exits 0 either way;
#   2. tsan.sh records a failing pass, keeps its report under findings/, prints
#      only the commit and the time, and exits 0;
#   3. seal.sh's sealed file is the same size with no finding, one, or more
#      than fit, and unseal.sh gives back what was sealed and how many were
#      left out;
#   4. restore.sh takes the newest unexpired artifact, and starts empty when
#      there is none;
#   5. corpus_pull.sh adds only inputs with new coverage and removes none;
#   6. file_findings.sh files one issue and one advisory per new bug (two
#      inputs of one bug are one bug; a bug already in an advisory is not
#      filed again), the issue's text names nothing, and the advisory names
#      the issue; and it fails on a history record three days old, not on one
#      a day old.
#
# Needs: python3, age and age-keygen (Ubuntu's age package).
# Run by: scripts/test/suite/source.sh (make test).
. "$(dirname "$0")/../lib/common.sh"
need python3 "python3"
AGE=${AGE:-age}
AGE_KEYGEN=${AGE_KEYGEN:-age-keygen}
command -v "$AGE" > /dev/null || fail "age is missing (Ubuntu: apt install age)"
command -v "$AGE_KEYGEN" > /dev/null || fail "age-keygen is missing (Ubuntu: apt install age)"
export AGE
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
bad=0
no() { error "$*"; bad=1; }

# --- The stand-in harness -----------------------------------------------------
# -runs=0 replays; -merge=1 copies into the first directory the files of the
# others that start "cov:" and are not there yet; otherwise it "fuzzes": adds
# two inputs to the first directory and, with STANDIN_CRASH=1, crashes once,
# as libFuzzer does under -ignore_crashes. A crash prints a report with three
# frames and the line naming the input it wrote.
cat > "$tmp/harness" <<'SH'
#!/usr/bin/env bash
F='#'   # a frame's mark, written so the line is not an issue reference
prefix=./ runs="" merge="" seed=1 dirs=()
for a in "$@"; do
    case "$a" in
        -runs=*) runs=${a#-runs=} ;;
        -merge=*) merge=${a#-merge=} ;;
        -seed=*) seed=${a#-seed=} ;;
        -artifact_prefix=*) prefix=${a#-artifact_prefix=} ;;
        -*) ;;
        *) dirs+=("$a") ;;
    esac
done
crash() {  # <input file contents>
    echo "==1==ERROR: AddressSanitizer: heap-buffer-overflow" >&2
    echo "    ${F}0 0x5555 in standin_parse tests/fuzz/standin.c:10" >&2
    echo "    ${F}1 0x5556 in standin_decode tests/fuzz/standin.c:20" >&2
    echo "    ${F}2 0x5557 in LLVMFuzzerTestOneInput tests/fuzz/standin.c:30" >&2
    local out="${prefix}crash-$(printf '%s' "$1" | sha1sum | cut -c1-12)"
    printf '%s' "$1" > "$out"
    echo "artifact_prefix='$prefix'; Test unit written to $out" >&2
}
if [ "$runs" = 0 ]; then
    for d in "${dirs[@]}"; do for f in "$d"/*; do
        [ -f "$f" ] || continue
        if [ "$(cat "$f")" = SECRET-CRASH ]; then crash "$(cat "$f")"; exit 1; fi
    done; done
    exit 0
fi
if [ "$merge" = 1 ]; then
    t=${dirs[0]}
    for d in "${dirs[@]:1}"; do for f in "$d"/*; do
        [ -f "$f" ] || continue
        case "$(cat "$f")" in cov:*) ;; *) continue ;; esac
        dup=0; for g in "$t"/*; do [ -f "$g" ] && cmp -s "$f" "$g" && dup=1; done
        [ "$dup" = 1 ] || cp "$f" "$t/$(basename "$f")"
    done; done
    exit 0
fi
printf 'cov:a%s' "$seed" > "${dirs[0]}/new-a"
printf 'cov:b%s' "$seed" > "${dirs[0]}/new-b"
[ "${STANDIN_CRASH:-}" = 1 ] && crash SECRET-CRASH
echo "${F}4096	DONE   cov: 57 ft: 91 corp: 3/12b exec/s: 100"
exit 0
SH
chmod +x "$tmp/harness"

# --- 1. fuzz.sh ---------------------------------------------------------------
clean_out=$(NIGHTLY_HARNESS_BIN="$tmp/harness" NIGHTLY_FUZZ_SECONDS=1 scripts/nightly/fuzz.sh standin "$tmp/clean" 2>&1) ||
    no "fuzz.sh failed without a crash"
rc=0
crash_out=$(STANDIN_CRASH=1 NIGHTLY_HARNESS_BIN="$tmp/harness" NIGHTLY_FUZZ_SECONDS=1 scripts/nightly/fuzz.sh standin "$tmp/s" 2>&1) || rc=$?
[ "$rc" = 0 ] || no "fuzz.sh exited $rc on a run that crashed"
ls "$tmp/s/corpus/standin/"new-a > /dev/null 2>&1 || no "fuzz.sh did not keep the grown corpus"
python3 -I - "$tmp/s/history/standin.jsonl" <<'PY' || no "fuzz.sh's history line is not as it should be"
import json, sys
lines = open(sys.argv[1]).read().splitlines()
assert len(lines) == 1, lines
r = json.loads(lines[0])
assert set(r) == {"time", "commit", "harness", "seed", "runs", "cov", "ft", "corpus"}, r
assert (r["harness"], r["runs"], r["cov"], r["ft"]) == ("standin", 4096, 57, 91), r
assert r["corpus"] >= 2, r
PY
ls "$tmp/s/findings/standin/"crash-* > /dev/null 2>&1 || no "the crash's input is not under findings/"
grep -q "standin_parse" "$tmp/s/findings/standin/run.log" 2>/dev/null || no "the sanitizer's report is not under findings/"
F="#"
case "$crash_out" in *SECRET-CRASH*|*standin_parse*|*"${F}0 "*) no "fuzz.sh printed the input or a frame: $crash_out" ;; esac
shape() { sed -E 's/[0-9]+/N/g; s/"commit": "[^"]*"/"commit": C/'; }
[ "$(shape <<<"$clean_out")" = "$(shape <<<"$crash_out")" ] ||
    no "fuzz.sh's output differs with a crash: '$clean_out' and '$crash_out'"
[ "$(find "$tmp" -path "$tmp/s/findings" -prune -o -type f -print | xargs grep -l SECRET-CRASH 2>/dev/null | grep -v "$tmp/harness" || true)" = "" ] ||
    no "the crash's input is somewhere besides findings/"

# --- 2. tsan.sh ---------------------------------------------------------------
cat > "$tmp/tsan" <<'SH'
#!/usr/bin/env bash
F='#'
if [ "${1:-}" = --list ]; then echo run_standin_tests; exit 0; fi
echo "test_standin: the threads"
echo "WARNING: ThreadSanitizer: data race" >&2
echo "    ${F}0 0x1 in racer standin.c:1" >&2
exit 66
SH
chmod +x "$tmp/tsan"
rc=0
tout=$(NIGHTLY_TSAN_BIN="$tmp/tsan" scripts/nightly/tsan.sh "$tmp/t" 2>&1) || rc=$?
[ "$rc" = 0 ] || no "tsan.sh exited $rc on a failing pass"
grep -q '"result": "fail"' "$tmp/t/history/threads.jsonl" 2>/dev/null || no "tsan.sh did not record the failure"
grep -q "data race" "$tmp/t/findings/threads/report.txt" 2>/dev/null || no "tsan.sh did not keep the report"
grep -q test_standin "$tmp/t/findings/threads/suite.txt" 2>/dev/null || no "tsan.sh did not name the suite"
case "$tout" in *race*|*racer*) no "tsan.sh printed the report: $tout" ;; esac

# --- 3. seal.sh and unseal.sh -------------------------------------------------
"$AGE_KEYGEN" -o "$tmp/key" 2> /dev/null
grep -o 'age1[0-9a-z]*' "$tmp/key" | head -n 1 > "$tmp/pub"
export NIGHTLY_RECIPIENT="$tmp/pub" NIGHTLY_SEAL_BYTES=65536
mkdir -p "$tmp/z/findings/none" "$tmp/z/findings/one" "$tmp/z/findings/many"
printf 'crash' > "$tmp/z/findings/one/crash-1"
for i in 1 2 3 4 5; do head -c 20000 /dev/zero | tr '\0' "$i" > "$tmp/z/findings/many/crash-$i"; done
for h in none one many; do scripts/nightly/seal.sh "$tmp/z" "$h" > /dev/null || no "seal.sh failed for $h"; done
sizes=$(for h in none one many; do stat -c %s "$tmp/z/sealed/$h.age" 2>/dev/null; done | sort -u | wc -l)
[ "$sizes" = 1 ] || no "the sealed files differ in size"
scripts/nightly/unseal.sh "$tmp/z/sealed/one.age" "$tmp/key" "$tmp/u1" || no "unseal.sh failed"
[ "$(cat "$tmp/u1/crash-1" 2>/dev/null)" = crash ] || no "unseal.sh did not give back the finding"
scripts/nightly/unseal.sh "$tmp/z/sealed/many.age" "$tmp/key" "$tmp/u3" || no "unseal.sh failed on the full one"
python3 -I -c 'import json, sys; m = json.load(open(sys.argv[1])); assert m["included"] + m["left_out"] == 5 and m["left_out"] > 0, m' \
    "$tmp/u3/MANIFEST.json" || no "the manifest does not count what was left out"
unset NIGHTLY_RECIPIENT NIGHTLY_SEAL_BYTES

# --- The stand-in gh ----------------------------------------------------------
# Answers from $GH_FIXTURES and appends each call (and any --input) to $GH_LOG.
mkdir -p "$tmp/bin"
cat > "$tmp/bin/gh" <<'SH'
#!/usr/bin/env bash
input=""
for a in "$@"; do [ "$a" = "-" ] && input=$(cat); done
printf '%s\n' "$*" >> "$GH_LOG"
[ -n "$input" ] && printf 'INPUT %s\n' "$input" >> "$GH_LOG"
case "$*" in
    *"/zip"*) id=$(sed -E 's#.*artifacts/([0-9]+)/zip.*#\1#' <<<"$*"); cat "$GH_FIXTURES/$id.zip" ;;
    *"actions/artifacts"*) cat "$GH_FIXTURES/artifacts.json" ;;
    *"POST repos/"*"/issues"*) n=$(( $(cat "$GH_FIXTURES/next") )); echo $((n + 1)) > "$GH_FIXTURES/next"; echo "{\"number\": $n}" ;;
    *"POST repos/"*"/security-advisories"*) echo '{"ghsa_id": "GHSA-xxxx-xxxx-xxxx"}' ;;
    *"security-advisories"*) cat "$GH_FIXTURES/advisories.json" ;;
    *) echo "stand-in gh: no answer for: $*" >&2; exit 1 ;;
esac
SH
chmod +x "$tmp/bin/gh"
zipdir() {  # <zip> <dir>: a zip of the directory's files, as Actions serves an artifact
    python3 -I -c 'import os, sys, zipfile
z = zipfile.ZipFile(sys.argv[1], "w")
for root, _, names in os.walk(sys.argv[2]):
    for n in names: p = os.path.join(root, n); z.write(p, os.path.relpath(p, sys.argv[2]))' "$1" "$2"
}

# --- 4. restore.sh ------------------------------------------------------------
fx="$tmp/fx4"; mkdir -p "$fx/c" "$fx/hist"
printf 'cov:old' > "$fx/c/old"; zipdir "$fx/11.zip" "$fx/c"
printf 'cov:new' > "$fx/c/new"; zipdir "$fx/12.zip" "$fx/c"
cat > "$fx/artifacts.json" <<'J'
{"artifacts": [{"id": 11, "name": "nightly-corpus-standin", "created_at": "2026-11-01T00:00:00Z", "expired": false},
               {"id": 12, "name": "nightly-corpus-standin", "created_at": "2026-11-02T00:00:00Z", "expired": false},
               {"id": 13, "name": "nightly-corpus-standin", "created_at": "2026-11-03T00:00:00Z", "expired": true}]}
J
PATH="$tmp/bin:$PATH" GH_FIXTURES="$fx" GH_LOG="$tmp/gh4.log" scripts/nightly/restore.sh standin "$tmp/r" owner/repo > /dev/null ||
    no "restore.sh failed"
[ -f "$tmp/r/corpus/standin/new" ] || no "restore.sh did not take the newest unexpired artifact"
grep -q "artifacts/13/zip" "$tmp/gh4.log" && no "restore.sh took an expired artifact"
[ -d "$tmp/r/history" ] || no "restore.sh did not start an empty history"

# --- 5. corpus_pull.sh --------------------------------------------------------
# Into a copy of the tree's layout: the script works on tests/fuzz/corpus.
mkdir -p "$tmp/p/store/corpus/standin"
printf 'cov:new-one' > "$tmp/p/store/corpus/standin/n1"
printf 'nothing-new' > "$tmp/p/store/corpus/standin/n2"
mkdir -p tests/fuzz/corpus/standin-pull
printf 'cov:existing' > tests/fuzz/corpus/standin-pull/kept
mv "$tmp/p/store/corpus/standin" "$tmp/p/store/corpus/standin-pull"
NIGHTLY_HARNESS_BIN="$tmp/harness" scripts/nightly/corpus_pull.sh standin-pull "$tmp/p/store" > /dev/null ||
    no "corpus_pull.sh failed"
[ "$(cat tests/fuzz/corpus/standin-pull/kept 2>/dev/null)" = cov:existing ] || no "corpus_pull.sh changed an existing input"
[ -f tests/fuzz/corpus/standin-pull/n1 ] || no "corpus_pull.sh did not add the input with new coverage"
[ -f tests/fuzz/corpus/standin-pull/n2 ] && no "corpus_pull.sh added an input with no new coverage"
rm -rf tests/fuzz/corpus/standin-pull

# --- 6. file_findings.sh ------------------------------------------------------
fx="$tmp/fx6"; mkdir -p "$fx"
"$AGE_KEYGEN" -o "$tmp/key6" 2> /dev/null
grep -o 'age1[0-9a-z]*' "$tmp/key6" | head -n 1 > "$tmp/pub6"
mkdir -p "$tmp/f/findings/standin"
report() {  # <frame 0> <input>
    printf '==1==ERROR: AddressSanitizer: heap-buffer-overflow\n    %s0 0x1 in %s a.c:1\n    %s1 0x2 in mid b.c:2\n    %s2 0x3 in LLVMFuzzerTestOneInput c.c:3\nTest unit written to ./crash-%s\n' "$F" "$1" "$F" "$F" "$2"
}
{ report bug_one aaa; report bug_one bbb; report bug_two ccc; report bug_known ddd; } > "$tmp/f/findings/standin/run.log"
for i in aaa bbb ccc ddd; do printf 'input-%s' "$i" > "$tmp/f/findings/standin/crash-$i"; done
NIGHTLY_RECIPIENT="$tmp/pub6" scripts/nightly/seal.sh "$tmp/f" standin > /dev/null || no "seal.sh failed for the findings fixture"
mkdir -p "$fx/s" "$fx/h"; cp "$tmp/f/sealed/standin.age" "$fx/s/"; zipdir "$fx/21.zip" "$fx/s"
known=$(python3 -I -c 'import hashlib; print(hashlib.sha256(b"standin\nbug_known\nmid\nLLVMFuzzerTestOneInput").hexdigest())')
# The tracker's prefix, assembled so this file does not cite an issue
# (scripts/policy/refs.sh).
px=$(printf 'O%s' C)
printf '[{"ghsa_id": "GHSA-old", "description": "%s-400\\n\\nSignature: %s\\n"}]\n' "$px" "$known" > "$fx/advisories.json"
echo 501 > "$fx/next"
history_at() {  # <seconds>: the history artifact, its newest record at that time
    printf '{"time": %s, "commit": "abc123", "harness": "standin"}\n' "$1" > "$fx/h/standin.jsonl"; zipdir "$fx/22.zip" "$fx/h"
}
cat > "$fx/artifacts.json" <<'J'
{"artifacts": [{"id": 21, "name": "nightly-sealed-standin", "created_at": "2026-11-02T00:00:00Z", "expired": false},
               {"id": 22, "name": "nightly-history-standin", "created_at": "2026-11-02T00:00:00Z", "expired": false}]}
J
now=1800000000
history_at $((now - 86400))
PATH="$tmp/bin:$PATH" GH_FIXTURES="$fx" GH_LOG="$tmp/gh6.log" NIGHTLY_REPO=owner/repo NIGHTLY_AGE_KEY="$(cat "$tmp/key6")" \
    scripts/nightly/file_findings.sh --now "$now" > "$tmp/ff.out" 2>&1 || no "file_findings.sh failed: $(cat "$tmp/ff.out")"
issues=$(grep -c '^api -X POST repos/owner/repo/issues' "$tmp/gh6.log" || true)
advisories=$(grep -c '^api -X POST repos/owner/repo/security-advisories' "$tmp/gh6.log" || true)
[ "$issues" = 2 ] && [ "$advisories" = 2 ] || no "file_findings.sh filed $issues issue(s) and $advisories advisory(ies), not 2 and 2"
python3 -I - "$tmp/gh6.log" "$px" <<'PY' || no "the issues or advisories are not as they should be"
import json, sys
inputs = [json.loads(l[len("INPUT "):]) for l in open(sys.argv[1]) if l.startswith("INPUT ")]
issues = [i for i in inputs if "title" in i]
advs = [i for i in inputs if "summary" in i]
for i in issues:
    assert i["title"] == "Security issue" and i["body"] == "Details are held privately until the fix ships.", i
    assert sorted(i["labels"]) == ["needs-grooming", "security"], i
px = sys.argv[2]
assert sorted(a["summary"] for a in advs) == [px + "-501", px + "-502"], advs
for a in advs:
    assert a["description"].startswith(a["summary"] + "\n") and "Signature: " in a["description"], a
    assert "Commit: abc123" in a["description"] and "Harness: standin" in a["description"], a
PY
history_at $((now - 3 * 86400))
: > "$tmp/gh6b.log"
echo '[]' > "$fx/advisories.json"
rc=0
PATH="$tmp/bin:$PATH" GH_FIXTURES="$fx" GH_LOG="$tmp/gh6b.log" NIGHTLY_REPO=owner/repo NIGHTLY_AGE_KEY="$(cat "$tmp/key6")" \
    scripts/nightly/file_findings.sh --now "$now" > "$tmp/ff2.out" 2>&1 || rc=$?
[ "$rc" != 0 ] || no "file_findings.sh passed with a history record three days old"
grep -q "3.0 days old" "$tmp/ff2.out" || no "file_findings.sh did not name the record's age: $(cat "$tmp/ff2.out")"

[ "$bad" = 0 ] || exit 1
ok "fuzz.sh, tsan.sh, seal.sh and unseal.sh, restore.sh, corpus_pull.sh and file_findings.sh do what the nightly run needs, and print nothing about a finding"
