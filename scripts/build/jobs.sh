#!/usr/bin/env bash
# scripts/build/jobs.sh: how many compiles a build runs at once on this machine.
#
# The smaller of the CPUs (nproc) and the memory in whole GiB, at least 1: a
# compile can take most of a GiB, so a machine with many cores and little
# memory (a WSL guest, a small runner) is held to what its memory allows.
# The Makefile's default -j, every scripts/build/*.sh library build and
# Emscripten (EMCC_CORES) take it (docs/details/TESTING.md, "One build at a
# time").
#
# OC_JOBS_NPROC and OC_JOBS_MEMINFO (a file in /proc/meminfo's form) stand in
# for the machine, for the test.
#
# Needs: nproc (coreutils), /proc/meminfo.
# Run by: the Makefile; scripts/build/*.sh.
# Tested by: scripts/test/suite/jobs.sh.
set -euo pipefail
cpus="${OC_JOBS_NPROC:-$(nproc 2>/dev/null || echo 1)}"
meminfo="${OC_JOBS_MEMINFO:-/proc/meminfo}"
kb="$(awk '/^MemTotal:/ { print $2; exit }' "$meminfo" 2>/dev/null || true)"
gib=$(( ${kb:-0} / 1048576 ))
n=$cpus
[ "$gib" -lt "$n" ] && n=$gib
[ "$n" -ge 1 ] || n=1
echo "$n"
