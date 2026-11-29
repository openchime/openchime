#!/usr/bin/env bash
# scripts/dist/require_ci.sh <target>
#
# make dist builds and checks what a release ships -- the daemon's packages,
# the image, the Windows installers, the Linux client's packages -- and runs in
# the release-candidate only, in CI: those builds need the release's
# compilers, sysroots and tools, which a developer's machine is not for.
# GitHub Actions sets CI; anywhere else this stops the target before it builds
# anything. Locally, the commands are make build and make test.
#
# Run by: make dist (its first step).
. "$(dirname "$0")/../test/lib/common.sh"
if [ -z "${CI:-}" ]; then
    echo "make ${1:-this target} runs in the release-candidate, in CI only; locally, run make build and make test" >&2
    exit 2
fi
