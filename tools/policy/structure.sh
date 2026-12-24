#!/usr/bin/env bash
# tools/policy/structure.sh
#
# The tree against docs/STRUCTURE.md, over the files git tracks, section by
# section: the root's files and directories (§1, §2); a submodule's layout,
# which of them have tests, and what depends on what (§3); components, parts,
# platform parts, private headers and what a public header may vary by (§4);
# names, header guards, and what a header and a source may declare (§5); the
# test folders and what a test is (§6); build/ (§7), external/ (§8), docs/
# (§9) and tools/ (§10). Prints each violation and exits 1 if there is one.
#
# Needs: git, grep, sed, awk, tsort.
# Run by: .github/workflows/pr-policy.yml.
set -uo pipefail
cd "$(dirname "$0")/../.."
fail=0
no() { echo "structure: $*" >&2; fail=1; }
files=$(git ls-files)

# §1, §2: the root.
for e in $(printf '%s\n' "$files" | cut -d/ -f1 | sort -u); do
    case "$e" in
        README.md|LICENSE|Makefile|Dockerfile|.gitignore|.gitattributes|.github|.githooks) ;;
        libs|tests|data|external|tools|docs|examples|extras) ;;
        build|_build) no "'$e/' is committed: it holds what the build writes, and is never committed (docs/STRUCTURE.md §7)" ;;
        *) no "the root holds '$e', which docs/STRUCTURE.md does not allow" ;;
    esac
done
# §7: build/ is ignored.
git check-ignore -q build/x || no ".gitignore does not ignore build/ (docs/STRUCTURE.md §7)"

# §6.1: tests/ holds the three suites and nothing else.
for e in $(printf '%s\n' "$files" | sed -n 's|^tests/\([^/]*\).*|\1|p' | sort -u); do
    case "$e" in test|nightly|fuzzing) ;; *) no "tests/ holds '$e'" ;; esac
done
# §6.1, §6.2: what each suite's folder holds. test/ and nightly/: C files,
# headers and data/. fuzzing/: C files, headers, dictionaries and crashes/.
# A library's tests/ holds only suite folders. No nightly data/ holds a
# baseline: its frames and manifest are kept in the bucket.
while read -r f; do
    [ -n "$f" ] || continue
    d=${f%%/tests/*}; [ "$d" != "$f" ] || d=""; r=${f#"${d:+$d/}"tests/}; suite=${r%%/*}; in=${r#*/}
    case "$suite:$in" in
        nightly:data/*.png|nightly:data/*.tree.json|nightly:data/*.manifest)
            no "$f is a baseline file: a baseline is kept in the bucket, never in the repository (docs/STRUCTURE.md §6.1)" ;;
        test:data/*|nightly:data/*|fuzzing:crashes/*) ;;
        *:*/*) no "$f: tests/$suite/ holds no folder '${in%%/*}' (docs/STRUCTURE.md §6.1)" ;;
        test:*.c|test:*.h|nightly:*.c|nightly:*.h|fuzzing:*.c|fuzzing:*.h|fuzzing:*.dict) ;;
        *) no "$f does not belong in tests/$suite/ (docs/STRUCTURE.md §6.1)" ;;
    esac
done < <(printf '%s\n' "$files" | grep -E '^(tests|libs/[^/]+/tests)/[^/]+/')
while read -r f; do [ -z "$f" ] || no "$f: a library's tests/ holds test/, nightly/ and fuzzing/ (docs/STRUCTURE.md §6.2)"; done \
    < <(printf '%s\n' "$files" | grep -E '^libs/[^/]+/tests/' | grep -vE '^libs/[^/]+/tests/(test|nightly|fuzzing)/')
# §6.1: only the project's test/ and nightly/ have a runner.
while read -r f; do [ -z "$f" ] || no "$f: only the project's test/ and nightly/ have a runner (docs/STRUCTURE.md §6.1)"; done \
    < <(printf '%s\n' "$files" | grep -E '^libs/[^/]+/tests/[^/]+/main\.c$|^tests/fuzzing/main\.c$')

# §8: external/ holds one folder a project, named without its version.
while read -r f; do [ -z "$f" ] || no "$f: external/ holds nothing but a folder a project (docs/STRUCTURE.md §8)"; done \
    < <(printf '%s\n' "$files" | grep -E '^external/[^/]+$')
for e in $(printf '%s\n' "$files" | sed -n 's|^external/\([^/]*\)/.*|\1|p' | sort -u); do
    case "$e" in *[0-9].[0-9]*|*-[0-9]*|*_[0-9]*) no "external/$e is named with its version (docs/STRUCTURE.md §8)" ;; esac
    grep -qiF -- "$e" docs/details/VENDORS.md ||
        no "external/$e is not listed in docs/details/VENDORS.md (docs/STRUCTURE.md §8)"
done

# §10: tools/ holds common.sh and its nine folders; make/ holds make
# fragments. A tool is a bash script or a C program: no file of another
# scripting language, no other interpreter on a first line, and no script
# that calls one.
for e in $(printf '%s\n' "$files" | sed -n 's|^tools/\([^/]*\).*|\1|p' | sort -u); do
    case "$e" in common.sh|make|build|dist|packaging|release|nightly|policy|gen|manual) ;;
        *) no "tools/ holds '$e' (docs/STRUCTURE.md §10)" ;; esac
done
while read -r f; do [ -z "$f" ] || no "$f: tools/make/ holds the make fragments, <concern>.mk (docs/STRUCTURE.md §10)"; done \
    < <(printf '%s\n' "$files" | grep '^tools/make/' | grep -vE '^tools/make/[a-z0-9_]+\.mk$')
langs='python[0-9.]*|perl|ruby|node|php|lua|tclsh'
while read -r f; do
    [ -n "$f" ] || continue
    case "$f" in *.py|*.pl|*.rb|*.js|*.php|*.lua|*.tcl) case "$f" in tools/manual/web/*) ;; *) no "$f: a tool is a bash script or a C program (docs/STRUCTURE.md §10)" ;; esac ;; esac
    case "$f" in *.png|*.ogg|*.ico|*.c|*.h|*.html|*.js|*.css|*.svg) continue ;; esac
    first=$(head -n 1 "$f" | tr -d '\0')
    case "$first" in '#!'*) grep -qE '^#!(/usr/bin/env bash|/bin/bash|/bin/sh)([[:space:]]|$)' <<< "$first" ||
        no "$f starts '$first': a tool is a bash script or a C program (docs/STRUCTURE.md §10)" ;; esac
    n=$(grep -nE "(^|[^A-Za-z0-9_./-])($langs)([[:space:]]|\$)" "$f" | grep -vE '^[0-9]+:[[:space:]]*#' | head -1 | cut -d: -f1)
    [ -z "$n" ] || no "$f:$n calls a scripting language: a script calls bash, C programs and the standard Unix tools (docs/STRUCTURE.md §10)"
done < <(printf '%s\n' "$files" | grep -E '^(tools|\.github|\.githooks)/|^(Makefile|Dockerfile)$')

# §3, §4: each submodule's layout.
for lib in $(printf '%s\n' "$files" | sed -n 's|^libs/\([^/]*\)/.*|\1|p' | sort -u); do
    for e in $(printf '%s\n' "$files" | sed -n "s|^libs/$lib/\([^/]*\)/.*|\1|p" | sort -u); do
        case "$e" in src|tests|data|docs|examples) ;; *) no "libs/$lib/ holds '$e'" ;; esac
    done
    grep -q "^libs/$lib/[^/]*$" <<< "$files" && no "libs/$lib/ holds a file in its root"
    ns=$(printf '%s\n' "$files" | sed -n "s|^libs/$lib/src/\([^/]*\)/.*|\1|p" | sort -u)
    [ "$(printf '%s\n' "$ns" | grep -c .)" = 1 ] || no "libs/$lib/src/ holds $(printf '%s ' $ns)rather than one namespace"
    while read -r f; do [ -z "$f" ] || no "$f is not a source in libs/$lib/src/<namespace>/"; done \
        < <(printf '%s\n' "$files" | grep "^libs/$lib/src/" | grep -vE "^libs/$lib/src/[a-z0-9_]+/[^/]+\.(c|h)$")
done

# §3, §6.2: the self-contained libraries, the programs, and each one's
# namespace. Only a self-contained library has a tests/ of its own, and it
# includes no other submodule's headers but another self-contained library's.
# Nothing outside a program's submodule but a suite includes its headers.
kits="nnkit ttskit sttkit sumkit pdfkit segkit wasmkit pykit sdltext tuikit"
programs="openchimed octui ocgui"
ns_of() { printf '%s\n' "$files" | sed -n "s|^libs/$1/src/\([^/]*\)/.*|\1|p" | sort -u | head -1; }
all_ns=$(printf '%s\n' "$files" | sed -n 's|^libs/[^/]*/src/\([^/]*\)/.*|\1|p' | sort -u)
kit_ns=$(for l in $kits; do ns_of "$l"; done)
includes() {  # the submodule namespaces the given files include
    xargs -r sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([a-z]*\)\/.*/\1/p' | sort -u | grep -xF "$all_ns"
}
for lib in $(printf '%s\n' "$files" | sed -n 's|^libs/\([^/]*\)/tests/.*|\1|p' | sort -u); do
    case " $kits " in *" $lib "*) ;; *) no "libs/$lib/ has a tests/: only a self-contained library has its own (docs/STRUCTURE.md §6.2)" ;; esac
done
for lib in $kits; do
    for dep in $(printf '%s\n' "$files" | grep -E "^libs/$lib/(src|tests)/.*\.(c|h)$" | includes); do
        grep -qxF "$dep" <<< "$kit_ns" || no "libs/$lib/ includes $dep/: a self-contained library depends only on another (docs/STRUCTURE.md §3)"
    done
done
for lib in $programs; do
    ns=$(ns_of "$lib")
    grep -q "^libs/$lib/src/$ns/main\.c$" <<< "$files" || no "libs/$lib/ has no src/$ns/main.c: a program has one main() there (docs/STRUCTURE.md §3)"
    while read -r f; do
        [ -z "$f" ] || no "$f includes $ns/: nothing depends on a program (docs/STRUCTURE.md §3)"
    done < <(printf '%s\n' "$files" | grep -E '^libs/[^/]+/src/.*\.(c|h)$' | grep -v "^libs/$lib/" |
             xargs -r grep -lE "^[[:space:]]*#[[:space:]]*include[[:space:]]*\"$ns/")
done

# §4: submodules depend on each other without cycles. Each edge is a
# submodule including another's header; tsort fails on a cycle.
edges=$(for src in $(printf '%s\n' "$files" | sed -n 's|^libs/[^/]*/src/\([^/]*\)/.*|\1|p' | sort -u); do
    printf '%s\n' "$files" | grep "^libs/[^/]*/src/$src/" | while read -r f; do
        sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([a-z]*\)\/.*/\1/p' "$f"
    done | sort -u | while read -r dep; do
        [ "$dep" = "$src" ] || ! grep -q "^libs/[^/]*/src/$dep/" <<< "$files" || echo "$dep $src"
    done
done)
if ! out=$(printf '%s\n' "$edges" | tsort 2>&1 >/dev/null) || [ -n "$out" ]; then
    no "submodules depend on each other in a cycle: $(printf '%s' "$out" | tr '\n' ' ')"
fi

# §5: every file and folder outside external/ and the tool-support folders is
# named in lowercase letters, digits, '_' and '.', but for the names an outside
# format fixes: the MSIX package's, the freedesktop application ID's, and a
# language's data directory (its BCP 47 tag).
while read -r f; do [ -z "$f" ] || no "$f is not named in lowercase letters, digits, '_' and '.' (docs/STRUCTURE.md §5)"; done \
    < <(printf '%s\n' "$files" | grep -vE '^(external|docs|\.github|\.githooks)/|^(README\.md|LICENSE|Makefile|Dockerfile|\.[a-z]+)$' |
        grep -vE '^tools/packaging/windows/msix/' |
        awk -F/ '{ for (i = 1; i <= NF; i++) { n = $i
                     if (n ~ /^io\.openchime\.OpenChime\./ || n ~ /^[a-z][a-z][a-z]?-[A-Z][A-Z]$/) continue
                     if (n ~ /[^a-z0-9_.]/) { print; next } } }')

# §4: a source is a component's (<stem>.c beside <stem>.h), a part of one
# (<stem>.<part>.c), or a program's main.c. A name has at most two parts, and
# the second of two is a platform: linux, win32, web, native or none. A
# private header (<stem>.priv.h) belongs to a component with sources, and only
# that component's own sources and the suites that test it include it, never
# a header.
suite_re='^(tests|libs/[^/]+/tests)/(test|nightly|fuzzing)/[^/]+\.c$'
while read -r f; do
    [ -n "$f" ] || continue
    d=$(dirname "$f"); b=$(basename "$f"); stem=${b%%.*}
    rest=${b#*.}; rest=${rest%.*}                       # the parts, '.' between them; the extension when none
    case "$rest" in
        c|h) ;;
        *.*.*) no "$f has more than two parts (docs/STRUCTURE.md §4)" ;;
        *.*) case "${rest#*.}" in linux|win32|web|native|none) ;;
                 *) no "$f: the second of two parts is a platform: linux, win32, web, native or none (docs/STRUCTURE.md §4)" ;; esac ;;
    esac
    case "$b" in
        main.c) ;;
        *.priv.h) { [ -f "$d/$stem.c" ] || compgen -G "$d/$stem.*.c" >/dev/null; } || no "$f is a private header of no component with sources (docs/STRUCTURE.md §4)"
                  inc=$(git grep -lF "\"${d##*/}/$b\"" -- '*.c' '*.h' | grep -vE "^$d/$stem(\.[a-z0-9_]+)*\.c\$|$suite_re")
                  [ -z "$inc" ] || no "$f is included by $(printf '%s ' $inc)which is neither its component's source nor a suite (docs/STRUCTURE.md §4)" ;;
        *.c) [ -f "$d/$stem.h" ] || no "$f has no header $stem.h: a source is a component's, or a part of one (docs/STRUCTURE.md §4)" ;;
    esac
done < <(grep -E '^libs/[^/]+/src/[^/]+/[^/]+\.(c|h)$' <<< "$files")

# §4: a public header varies only by its target platform, and by the test
# seams and the harness. Its conditionals test the platform's own macros,
# OC_TEST_SEAMS, OC_HARNESS and
# the build id the build may give (docs/MAKE.md, OC_BUILD_ID); nothing else.
# §5: its guard is its path under src/ in capitals, and it has no #pragma once.
# §5: it declares no variable that is not const; a private header may.
while read -r f; do
    [ -n "$f" ] || continue
    guard=$(printf '%s' "${f#libs/*/src/}" | tr 'a-z/.' 'A-Z__')
    grep -q "^#ifndef $guard\$" "$f" || no "$f: its header guard is $guard (docs/STRUCTURE.md §5)"
    ! grep -qE '^[[:space:]]*#[[:space:]]*pragma[[:space:]]+once' "$f" || no "$f uses #pragma once (docs/STRUCTURE.md §5)"
    case "$f" in *.priv.h) continue ;; esac
    while read -r hit; do
        [ -z "$hit" ] || no "$f:${hit%%:*}: a public header varies only by its target platform: '${hit#*:}' (docs/STRUCTURE.md §4)"
    done < <(grep -nE '^[[:space:]]*#[[:space:]]*(if|ifdef|ifndef|elif)([[:space:]]|\()' "$f" | grep -v "^[0-9]*:#ifndef $guard\$" |
             sed -E 's/^([0-9]+):[[:space:]]*#[[:space:]]*/\1:/' |
             awk -F: 'BEGIN { split("if ifdef ifndef elif defined _WIN32 __EMSCRIPTEN__ __linux__ WIN32_LEAN_AND_MEAN OC_TEST_SEAMS OC_HARNESS OCW_BUILD_ID", a, " ")
                              for (i in a) ok[a[i]] = 1 }
                      { c = $0; sub(/^[0-9]+:/, "", c); t = c; sub(/[ \t]*\/\*.*$/, "", t)
                        n = split(t, w, /[^A-Za-z0-9_]+/); bad = 0
                        for (i = 1; i <= n; i++) if (w[i] != "" && !(w[i] in ok)) bad = 1
                        if (bad) print $1 ":" c }')
    while read -r hit; do
        [ -z "$hit" ] || no "$f:${hit%%:*}: a header declares no variable that is not const: '${hit#*:}' (docs/STRUCTURE.md §5)"
    done < <(grep -nE '^[[:space:]]*extern[[:space:]]' "$f" | grep -vE 'extern[[:space:]]+"C"' |
             awk '{ l = $0; sub(/^[0-9]+:[ \t]*/, "", l); sub(/[ \t]*(\/\*|\/\/).*$/, "", l)
                    if (l ~ /\(\*[ \t]*[A-Za-z_0-9]+[ \t]*\)/) { if (l !~ /\(\*[ \t]*const[ \t]/) print; next }    # a function pointer
                    d = l; while (match(d, /\[[^][]*\]/)) d = substr(d, 1, RSTART - 1) substr(d, RSTART + RLENGTH); if (d ~ /\(/) next                                                                           # a function
                    if (l ~ /^extern[ \t]+const[ \t]/ && l !~ /\*/) next                                             # const data
                    if (l ~ /\*[ \t]*const[ \t]+[A-Za-z_0-9]+[ \t]*(\[[^]]*\])*[ \t]*;/) next                        # a const pointer
                    if (l ~ /^extern[ \t]+const[ \t].*\[[^]]*\][ \t]*;/ && l !~ /\*/) next
                    print }' | sed -E 's/^([0-9]+):[[:space:]]*/\1:/')
done < <(grep -E '^libs/[^/]+/src/[^/]+/[^/]+\.h$' <<< "$files")

# §5: a file-local function is static and carries no namespace prefix; a
# file-local variable that outlives a call is static and named g_<name>.
statics_awk='
function check(decl,    s, n, i, w, name, k, parts, p) {
    s = decl
    while (match(s, /\{[^{}]*\}/)) s = substr(s, 1, RSTART - 1) " " substr(s, RSTART + RLENGTH)
    while (match(s, /\[[^][]*\]/)) s = substr(s, 1, RSTART - 1) substr(s, RSTART + RLENGTH)
    sub(/[ \t]*=.*$/, "", s); sub(/;.*$/, "", s)
    if (s ~ /^static[ \t]+const[ \t]/ || s ~ /[ \t*]const[ \t]+[A-Za-z_0-9]+[ \t]*$/) return
    p = index(s, "(")
    if (p && substr(s, p, 2) == "(*") {                              # a function pointer
        match(s, /\(\*[ \t]*[A-Za-z_0-9]+/); name = substr(s, RSTART, RLENGTH); gsub(/[(* \t]/, "", name)
        if (name !~ /^g_/) print file ":" line ": the static variable " name " is not named g_<name>"
        return
    }
    if (p) return                                                    # a function
    k = split(s, parts, /,/)
    for (i = 1; i <= k; i++) {
        n = split(parts[i], w, /[ \t*]+/); name = w[n]; if (name == "") name = w[n - 1]
        if (name != "" && name !~ /^g_/) print file ":" line ": the static variable " name " is not named g_<name>"
    }
}
FNR == 1 { pending = "" }
pending != "" { pending = pending " " $0; if ($0 ~ /^\}.*;/) { check(pending); pending = "" } next }
/^static[ \t]/ {
    file = FILENAME; line = FNR
    p = index($0, "("); e = index($0, "="); c = index($0, ";")
    if (p && (!e || p < e) && (!c || p < c) && substr($0, p, 2) != "(*") {       # a function
        s = substr($0, 1, p - 1); n = split(s, w, /[ \t*]+/)
        if (w[n] ~ ("^" ns "_") && w[n] !~ /_seam/) print file ":" line ": the static function " w[n] " carries the namespace"
        next
    }
    if (c || e) { check($0); next }
    if ($0 ~ /^static[ \t]+(struct|union|enum)[ \t]*[A-Za-z_0-9]*[ \t]*\{[ \t]*$/) pending = $0
}'
for d in $(printf '%s\n' "$files" | sed -n 's|^\(libs/[^/]*/src/[^/]*\)/.*|\1|p' | sort -u); do
    while read -r msg; do [ -z "$msg" ] || no "$msg (docs/STRUCTURE.md §5)"; done \
        < <(printf '%s\n' "$files" | grep -E "^$d/[^/]+\.c$" | xargs -r awk -v ns="${d##*/}" "$statics_awk")
done

# §4: a submodule's components depend on each other without cycles. Each edge
# is a component (its parts included) including another's header.
for d in $(printf '%s\n' "$files" | sed -n 's|^\(libs/[^/]*/src/[^/]*\)/.*|\1|p' | sort -u); do
    ns=${d##*/}
    edges=$(printf '%s\n' "$files" | grep -E "^$d/[^/]+\.(c|h)$" | while read -r f; do
        b=$(basename "$f"); from=${b%%.*}
        sed -n "s/^[[:space:]]*#[[:space:]]*include[[:space:]]*\"$ns\/\([a-z0-9_]*\)[.a-z0-9_]*\.h\".*/\1/p" "$f" |
            while read -r to; do [ "$to" = "$from" ] || echo "$to $from"; done
    done | sort -u)
    if ! out=$(printf '%s\n' "$edges" | tsort 2>&1 >/dev/null) || [ -n "$out" ]; then
        no "$d: components depend on each other in a cycle: $(printf '%s' "$out" | grep -o 'tsort: [a-z0-9_]*$' | sed 's/tsort: //' | sort -u | tr '\n' ' ')"
    fi
done

# §9: docs/ holds Markdown, where §9 puts it, and in details/ a format's JSON
# Schema.
while read -r f; do [ -z "$f" ] || no "$f: docs/ holds OVERVIEW, REQUIREMENTS, ARCHITECTURE, STRUCTURE and MAKE, and details/ and plans/, in Markdown named UPPERCASE.md, and a format's details/<format>.schema.json (docs/STRUCTURE.md §9)"; done \
    < <(printf '%s\n' "$files" | grep '^docs/' |
        grep -vE '^docs/(OVERVIEW|REQUIREMENTS|ARCHITECTURE|STRUCTURE|MAKE)\.md$|^docs/(details|plans)/[A-Z0-9]+(-[A-Z0-9]+)*\.md$|^docs/details/[a-z0-9]+(-[a-z0-9]+)*\.schema\.json$')
# §9: every document is listed in OVERVIEW.md; a document cites another by
# relative link, outside its code blocks and the generated settings reference
# (between the config-reference markers), and cites no issue.
docs=$(printf '%s\n' "$files" | grep -E '^docs/([^/]+/)?[^/]+\.(md|schema\.json)$')
doc_names=$(printf '%s\n' "$docs" | sed 's|.*/||')
for f in $docs; do
    [ "$f" = docs/OVERVIEW.md ] || grep -qF "(./${f#docs/})" docs/OVERVIEW.md || no "$f is not listed in docs/OVERVIEW.md (docs/STRUCTURE.md §9)"
    while read -r hit; do
        [ -z "$hit" ] || no "$f:${hit%%:*} names ${hit#*:} without a relative link (docs/STRUCTURE.md §9)"
    done < <(awk -v self="${f##*/}" -v names="$doc_names" '
        BEGIN { n = split(names, a, "\n"); for (i = 1; i <= n; i++) doc[a[i]] = 1 }
        /^<!-- config-reference -->/ { gen = 1; next }
        /^<!-- \/config-reference -->/ { gen = 0; next }
        gen { next }
        /^[ \t]*(```+|~~~+)[^`]*$/ { fence = !fence; next }
        fence { next }
        { s = $0; gsub(/\[[^]]*\]\([^)]*\)/, "", s)
          while (match(s, /[A-Z][A-Z0-9]*(-[A-Z0-9]+)*\.md/)) {
              name = substr(s, RSTART, RLENGTH); s = substr(s, RSTART + RLENGTH)
              if ((name in doc) && name != self) { print FNR ":" name; break } } }' "$f")
    n=$(grep -nE '(^|[^A-Za-z0-9])(OC|OP|BV)-[0-9]+([^0-9]|$)|([Ii]ssue|[Pp]ull request|PR) #[0-9]+|github\.com/[^ )]*/(issues|pull)/[0-9]+' "$f" | head -1 | cut -d: -f1)
    [ -z "$n" ] || no "$f:$n cites an issue (docs/STRUCTURE.md §9)"
done

# docs/details/WRITING-TESTS.md: a test-suite test does not read the real
# clock; the clock's own suite is the one that compares it with the system's,
# and a runner times its suites.
while read -r f; do
    [ -n "$f" ] || continue
    case "$f" in */main.c|tests/test/clock.c) continue ;; esac
    n=$(grep -nE '\bCLOCK_REALTIME\b|\bCLOCK_MONOTONIC\b|\btime\(NULL\)|\bgettimeofday\(' "$f" | head -1 | cut -d: -f1)
    [ -z "$n" ] || no "$f:$n: a test does not read the real clock: hold ocs/clock.h's (docs/details/WRITING-TESTS.md)"
done < <(printf '%s\n' "$files" | grep -E '^(tests/test|libs/[^/]+/tests/test)/[^/]+\.(c|h)$')

# Every path a comment in the tree's own code and scripts names exists: a
# path under one of the root's directories. Documents are not read. A
# component's stem (`ocd/netloop`) counts as its files.
while read -r msg; do [ -z "$msg" ] || no "$msg"; done < <(
    { git grep -nE '^\s*(/\*|\*|//).*(libs|tests|tools|external|docs)/' -- '*.c' '*.h' ':!external' ':!docs'
      git grep -nE '^\s*#.*(libs|tests|tools|external|docs)/' -- '*.sh' '*.mk' '*.yml' Makefile Dockerfile .githooks ':!external'
    } | awk '
        FNR == NR { have[$0] = 1; p = $0
                    while (sub(/\/[^\/]*$/, "", p)) have[p] = 1
                    s = $0; sub(/\.[^\/]*$/, "", s); while (s ~ /\.[^\/]*$/) sub(/\.[^\/]*$/, "", s); have[s] = 1; next }
        { f = $0; sub(/:.*/, "", f); r = substr($0, length(f) + 2); ln = r; sub(/:.*/, "", ln); s = substr(r, length(ln) + 2)
          re = "(^|[^A-Za-z0-9_./-])(libs|tests|tools|external|docs)/[A-Za-z0-9_./-]*[A-Za-z0-9_]"
          while (match(s, re)) { p = substr(s, RSTART, RLENGTH); s = substr(s, RSTART + RLENGTH)
              sub(/^[^A-Za-z.]/, "", p)
              if (p == "tools/list" || p == "tools/call" || (p in have) || (f ":" ln ":" p in seen)) continue
              seen[f ":" ln ":" p] = 1; print f ":" ln " names " p ", which is not in the tree" } }' <(printf '%s\n' "$files") -)

# And every file a comment names by itself -- `noise.h`, `dbwriter.c` -- is
# one the tree has, or one the build writes, or a platform SDK's header.
while read -r msg; do [ -z "$msg" ] || no "$msg"; done < <(
    { git grep -nE '^\s*(/\*|\*|//)' -- '*.c' '*.h' ':!external'
      git grep -nE '^\s*#' -- '*.sh' '*.mk' Makefile ':!external'
    } | awk '
        FNR == NR { n = $0; sub(/.*\//, "", n); have[n] = 1; next }
        BEGIN { split("suites.inc webapp_res.c webapp_res_test.c pw_common.c callrec_font.c ca_roots.c eff_words.c help_table.c windows.h roapi.h winstring.h propkey.h d2d1.h windows.ui.notifications.h windows.data.xml.dom.h a.b.c", x, " "); for (i in x) have[x[i]] = 1 }
        { f = $0; sub(/:.*/, "", f); r = substr($0, length(f) + 2); ln = r; sub(/:.*/, "", ln); s = substr(r, length(ln) + 2)
          while (match(s, /(^|[^A-Za-z0-9_\/.-])[a-z][a-z0-9_]*(\.[a-z0-9_]+)*\.(c|h|sh|mk)([^A-Za-z0-9_]|$)/)) {
              p = substr(s, RSTART, RLENGTH); s = substr(s, RSTART + RLENGTH)
              sub(/^[^a-z]/, "", p); sub(/[^A-Za-z0-9_]$/, "", p)
              if ((p in have) || (f ":" ln ":" p in seen)) continue
              seen[f ":" ln ":" p] = 1; print f ":" ln " names " p ", which is not in the tree" } }' <(printf '%s\n' "$files") -)

# §6.3: what a test folder's C files are.
c_files() { printf '%s\n' "$files" | grep -E "^$1/[^/]+\.c$"; }
for d in tests/test tests/nightly $(printf '%s\n' "$files" | sed -n 's|^\(libs/[^/]*/tests/\(test\|nightly\)\)/.*|\1|p' | sort -u); do
    for f in $(c_files "$d"); do
        n=$(basename "$f" .c)
        [ "$f" = tests/test/main.c ] || [ "$f" = tests/nightly/main.c ] && continue
        grep -q "^int run_${n}_tests(void)" "$f" || no "$f is not a suite: it does not define int run_${n}_tests(void)"
    done
done
for f in $(c_files tests/fuzzing) $(grep -E "^libs/[^/]+/tests/fuzzing/[^/]+\.c$" <<< "$files"); do
    grep -q "LLVMFuzzerTestOneInput" "$f" || no "$f is not a harness: it has no LLVMFuzzerTestOneInput"
done

# §6.3: a test is a static void test_<what>(void). Every test_ function in a
# suite has that form, and every function its runner calls that checks
# something (CHECK or SKIP) is a test_ function.
naming_awk='
{
    if (!infn && $0 ~ /^(static )?[^ ].*[a-zA-Z_][a-zA-Z0-9_]*\(.*\)[ ]*\{[ ]*$/) {
        sig = $0; sub(/\(.*$/, "", sig); n = split(sig, w, /[ *]+/); name = w[n]
        args = $0; sub(/^[^(]*\(/, "", args); sub(/\)[ ]*\{[ ]*$/, "", args)
        ret = $0; sub(/[ ]*\*?[a-zA-Z_][a-zA-Z0-9_]*\(.*$/, "", ret)
        fn_sig[name] = ret "|" args; fn_check[name] = 0; cur = name; infn = 1
        next
    }
    if (infn) {
        if ($0 ~ /CHECK\(|SKIP\(/) fn_check[cur] = 1
        fn_body[cur] = fn_body[cur] "\n" $0
        if ($0 ~ /^\}[ ]*$/) infn = 0
    }
}
END {
    for (f in fn_sig) if (f ~ /^test_/ && fn_sig[f] != "static void|void") print FILENAME ": " f " is not static void " f "(void)"
    b = fn_body["run_" suite "_tests"]
    while (match(b, /[a-zA-Z_][a-zA-Z0-9_]*[ ]*\(/)) {
        c = substr(b, RSTART, RLENGTH); sub(/[ ]*\($/, "", c); b = substr(b, RSTART + RLENGTH)
        if (c in fn_sig && fn_check[c] && c !~ /^test_/ && !(c in seen)) { seen[c] = 1; print FILENAME ": its runner calls " c ", which checks: a test is static void test_<what>(void)" }
    }
}'
while read -r f; do
    [ -n "$f" ] || continue
    case "$f" in */main.c) continue ;; esac
    while read -r msg; do [ -z "$msg" ] || no "$msg"; done < <(awk -v suite="$(basename "$f" .c)" "$naming_awk" "$f")
    # ...and one written on a single line, which the reading above does not see.
    while read -r hit; do
        [ -z "$hit" ] || no "$f:${hit%%:*}: a function named test_ is a test, static void test_<what>(void): '${hit#*:}'"
    done < <(awk '/^[A-Za-z_][^(;]*[ \t*]test_[A-Za-z0-9_]*\(.*\)[ \t]*\{.*\}[ \t]*$/ && !/^static void test_[A-Za-z0-9_]+\(void\)/ { s = $0; sub(/\(.*/, "", s); print FNR ":" s }' "$f")
done < <(printf '%s\n' "$files" | grep -E '^(tests/(test|nightly)|libs/[^/]+/tests/(test|nightly))/[^/]+\.c$')

# §6.3, docs/details/WRITING-TESTS.md: a test-suite test drives the code's
# steps itself; it does not sleep, start a thread or start a process -- nor
# does a helper header of its folder, and nor through a helper of its own
# whose name holds "sleep".
while read -r f; do
    [ -n "$f" ] || continue
    case "$f" in */main.c) continue ;; esac
    while read -r hit; do
        # The clock's own suite shows settling with a second thread (WRITING-TESTS.md).
        [ "$f" = tests/test/clock.c ] && [ "${hit#*:}" = "call pthread_create()" ] && continue
        [ -z "$hit" ] || no "$f:${hit%%:*}: a test does not ${hit#*:}: drive the code's steps (docs/details/WRITING-TESTS.md)"
    done < <(sed -n -E 's/.*\b([A-Za-z0-9_]*sleep[A-Za-z0-9_]*|pthread_create|ocs_thread_create|fork|system|popen)[[:space:]]*\(.*/\1/p;' "$f" \
             | sort -u | while read -r call; do
                 n=$(grep -nE "\\b$call[[:space:]]*\\(" "$f" | head -1 | cut -d: -f1)
                 echo "$n:call $call()"
             done)
done < <(printf '%s\n' "$files" | grep -E '^(tests/test|libs/[^/]+/tests/test)/[^/]+\.[ch]$')

# docs/details/TESTING.md §2.3a, "One wait, one look": in either suite, no time
# limit, no wait given a time, no real clock (but a runner's progress lines), and
# no step or barrier repeated up to a count until something is so. Comments and
# strings are passed over. Nor a check that is true whatever happened.
waits_awk='function count(s, ch,   n, i) { n = 0; for (i = 1; i <= length(s); i++) if (substr(s, i, 1) == ch) n++; return n }
{
    line = $0; gsub(/"([^"\\]|\\.)*"/, "\"\"", line); gsub(/\/\*[^*]*\*\//, "", line); sub(/\/\*.*$/, "", line); sub(/\/\/.*$/, "", line)
    L[FNR] = line; N = FNR
}
END {
    act = "(^|[^A-Za-z0-9_])(ui_sync|ui_clock_advance|ui_clock_upto|ui_daemon_clock|ui_advance|flow_advance|flow_clock|both_advance|synced|shows_synced|ui_wheel|ui_wire_until|ui_wire_next|ui_wire_recv|read_frame|read_frame_raw|rt_settle|poll|recv|recvfrom|ocs_clock_advance|[a-z_]*_step|[a-z_]*_seam_pump|[a-z_]*_seam_tick)[ ]*\\("
    for (i = 1; i <= N; i++) {
        if (L[i] !~ /(^|[^A-Za-z0-9_])for[ ]*\(/) continue
        h = L[i]; sub(/^.*[^A-Za-z0-9_]for[ ]*\(/, "for(", h)
        n = split(h, p, ";"); if (n < 3) continue
        if (p[2] !~ /[A-Za-z0-9_] *<=? *[A-Z0-9(]/) continue
        body = ""; d = 0; seen = 0
        for (j = i; j <= N; j++) {
            t = (j == i) ? h : L[j]
            body = body "\n" t
            d += count(t, "{") - count(t, "}")
            if (index(t, "{")) seen = 1
            if (seen ? d <= 0 : (t ~ /;[ ]*$/)) break
        }
        if (body !~ act) continue
        # Until something is so: said in the condition, or a way out of a loop
        # whose count is only a count of tries.
        v = p[2]; sub(/ *<.*$/, "", v); sub(/^.*[^A-Za-z0-9_]/, "", v)
        rest = substr(body, index(body, p[3]) + length(p[3]))
        out = body ~ /(^|[^A-Za-z0-9_])(break|return)[^A-Za-z0-9_]/
        if (p[2] ~ /&&/ || (out && rest !~ ("(^|[^A-Za-z0-9_])" v "([^A-Za-z0-9_]|$)"))) print i ": " h
    }
}
'
limits='SO_RCVTIMEO|SO_SNDTIMEO|SO_RCVTIMEO_NEW|sqlite3_busy_timeout|pthread_cond_timedwait|setitimer|alarm|usleep|nanosleep|sleep'
clocks='gettimeofday|clock_gettime|ocs_clock_real_ns|ocs_clock_real_ms'
while read -r f; do
    [ -n "$f" ] || continue
    while IFS=: read -r n what; do
        [ -z "$n" ] || no "$f:$n: $what (docs/details/TESTING.md §2.3a: one wait, with no limit, and one look)"
    done < <(
        code=$(sed -E 's/"([^"\\]|\\.)*"/""/g; s@/\*[^*]*\*/@@g; s@/\*.*$@@; s@^[[:space:]]*\*.*$@@; s@//.*$@@' "$f")
        grep -nE "\\b($limits)\\b" <<< "$code" | sed -E "s/^([0-9]+):.*\\b($limits)\\b.*/\1:a time limit or a sleep, \2/"
        case "$f" in */main.c) ;; *)
            grep -nE "\\b($clocks)[[:space:]]*\\(|(^|[^A-Za-z0-9_>.])time[[:space:]]*\\((NULL|0|&)" <<< "$code" | sed -E 's/^([0-9]+):.*/\1:reads a real clock/' ;;
        esac
        grep -nE '\b(poll|epoll_wait)[[:space:]]*\(' <<< "$code" | grep -vE ',[[:space:]]*(-1|0)[[:space:]]*\)' | sed -E 's/^([0-9]+):.*/\1:a wait on a descriptor given a time/'
        grep -nE '(^|[^A-Za-z0-9_])select[[:space:]]*\(' <<< "$code" | grep -vE ',[[:space:]]*NULL[[:space:]]*\)' | sed -E 's/^([0-9]+):.*/\1:a wait on a descriptor given a time/'
        grep -nE '\|\|[[:space:]]*1[[:space:]]*\)' <<< "$code" | sed -E 's/^([0-9]+):.*/\1:a check that cannot fail/'
        awk "$waits_awk" "$f" | sed -E 's/^([0-9]+):.*/\1:a step repeated up to a count until something is so/'
    )
done < <(printf '%s\n' "$files" | grep -E '^(tests/(test|nightly)|libs/[^/]+/tests/(test|nightly))/[^/]+\.[ch]$')

# main() only in a program's main.c, a runner, or a tool.
while read -r f; do [ -n "$f" ] && grep -qE '^int main\(' "$f" && no "$f defines main()"; done \
    < <(printf '%s\n' "$files" | grep -E '\.c$' | grep -vE '^(external|tools)/|^libs/[^/]+/src/[^/]+/main\.c$|^tests/(test|nightly)/main\.c$')

[ "$fail" = 0 ] && echo "structure: the tree is as docs/STRUCTURE.md says"
exit "$fail"
