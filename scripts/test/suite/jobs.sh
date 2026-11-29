#!/usr/bin/env bash
# scripts/test/suite/jobs.sh
#
# scripts/build/jobs.sh gives a build's compile count: the smaller of the CPUs
# and the memory in whole GiB, at least 1. With stand-in CPU counts and
# /proc/meminfo files, this runs it and checks the count it prints.
#
# Needs: nothing beyond bash and awk.
# Run by: scripts/test/suite/source.sh (make test).
. "$(dirname "$0")/../lib/common.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
bad=0
no() { error "$*"; bad=1; }

count() {  # <cpus> <MemTotal kB>: what jobs.sh prints
    printf 'MemTotal:       %s kB\nMemFree:         1024 kB\n' "$2" > "$tmp/meminfo"
    OC_JOBS_NPROC="$1" OC_JOBS_MEMINFO="$tmp/meminfo" scripts/build/jobs.sh
}
gib=1048576
[ "$(count 12 $((5 * gib + 100)))" = 5 ] || no "12 CPUs and 5 GiB gave $(count 12 $((5 * gib + 100))), not 5"
[ "$(count 4 $((32 * gib)))" = 4 ]      || no "4 CPUs and 32 GiB gave $(count 4 $((32 * gib))), not 4"
[ "$(count 8 $((gib / 2)))" = 1 ]        || no "8 CPUs and half a GiB gave $(count 8 $((gib / 2))), not 1"
[ "$(count 1 $((16 * gib)))" = 1 ]       || no "1 CPU and 16 GiB gave $(count 1 $((16 * gib))), not 1"
printf 'nothing here\n' > "$tmp/meminfo"
[ "$(OC_JOBS_NPROC=6 OC_JOBS_MEMINFO="$tmp/meminfo" scripts/build/jobs.sh)" = 1 ] || no "an unreadable memory size did not give 1"

[ "$bad" = 0 ] || exit 1
ok "the compile count is the smaller of the CPUs and the GiB of memory, and at least 1"
