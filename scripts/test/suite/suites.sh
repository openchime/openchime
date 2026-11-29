#!/usr/bin/env bash
# scripts/test/suite/suites.sh
#
# The suites, before every push: build/tests running every suite SUITES[]
# lists (tests/main.c, `build/tests --list all`), one after another in one
# process. Timing verdicts are judged (tests/check.h).
#
# Needs: build/tests.
# Run by: make test.
. "$(dirname "$0")/../lib/common.sh"
have build/tests "make test builds it"
export OC_TEST_ONLY
OC_TEST_ONLY=$(suites all ./build/tests)
# One after another, in one process, whatever the environment says
# (docs/details/TESTING.md, "One build at a time").
export OC_TEST_JOBS=1
exec ./build/tests
