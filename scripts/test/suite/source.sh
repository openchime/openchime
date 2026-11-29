#!/usr/bin/env bash
# scripts/test/suite/source.sh
#
# The checks a C test cannot make, because they read the tree's text, run
# before the suites: no two message types share an opcode (opcodes.sh); no
# file cites an issue by number (scripts/policy/refs.sh); the Makefile's typed
# targets are the ones its header names (make_targets.sh); the configuration
# registry is the one source of every OPENCHIME_* name, CONFIG.md's reference
# and the packaged environment file (config.sh); nothing that ships is a box
# in development mode (release_lint.sh); the tests wait on outcomes and
# compare markers, not words (tests_lint.sh); every third-party component the
# daemon links has its licence notice (notices.sh); a release lists, closes
# and sends the issues it shipped by the same rules (shipped_issues.sh); no retired
# deployment-model word is back in the tree (words.sh); the committed
# mbedTLS is the version the build names, built with nothing downloaded
# (vendored.sh); the wrapper every build runs under holds its rules
# (clean_run.sh: one build at a time, nothing left running); a build's
# compile count follows the machine (jobs.sh); the nightly suite's
# scripts work against stand-ins and print nothing about a finding
# (nightly.sh); the apt and rpm repositories take a release's packages, one
# version more of each package name per architecture (repo_update.sh); and
# the Flatpak repository takes a release's bundles, its summary signed
# (flatpak_repo.sh).
#
# Needs: the daemon built (config.sh asks it for its registry).
# Run by: make test.
. "$(dirname "$0")/../lib/common.sh"
scripts/test/suite/opcodes.sh shared/protocol.h
scripts/policy/refs.sh
# The rest are independent -- each works in a directory of its own -- so they
# run side by side, each one's output kept and printed whole, in this order, and
# any that failed named at the end.
checks="make_targets config release_lint tests_lint steps dist_builds notices shipped_issues speech_sources workflow_rules words vendored clean_run jobs nightly repo_update flatpak_repo"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
for check in $checks; do
    ( scripts/test/suite/$check.sh >"$out/$check" 2>&1; echo $? >"$out/$check.rc" ) &
done
wait
failed=""
for check in $checks; do
    cat "$out/$check"
    [ "$(cat "$out/$check.rc" 2>/dev/null)" = 0 ] || failed="$failed $check"
done
[ -z "$failed" ] || { echo "source: FAIL:$failed" >&2; exit 1; }
