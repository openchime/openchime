#!/usr/bin/env bash
# scripts/test/suite/dist_builds.sh: what `make dist PART=packages` builds is
# the daemon a release ships -- every feature, with the data it carries beside
# it -- asked of make itself (a dry run of the part's build), not read from the
# makefiles. `make dist` runs only in CI, so this is where a local run sees it.
#
# Run by: scripts/test/suite/source.sh.
. "$(dirname "$0")/../lib/common.sh"
all=$(make -n --no-print-directory dist-build-packages 2>/dev/null) || fail "make -n dist-build-packages failed"
out=$(head -1 <<<"$all")
for sw in RELEASE=1 TTS=1 STT=1 SUM=1 WEB=1 EXPORT=1 CALLREC=1; do
    grep -qw -- "$sw" <<<"$out" || fail "make dist PART=packages builds the daemon without $sw: $out"
done
ok "make dist PART=packages builds the release daemon with every feature"
