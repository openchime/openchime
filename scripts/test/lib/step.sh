#!/usr/bin/env bash
# scripts/test/lib/step.sh <name> <command...>
# scripts/test/lib/step.sh --report
#
# The first form runs <command>, adds "<name> <milliseconds>" to the run's
# step file (OC_STEP_TIMES), prints how long it took, and exits as <command>
# did. The second prints every step, slowest first, then the build's share --
# the time since OC_STEP_T0 (milliseconds since 1970, set where make test
# began) that no step accounts for -- and the total, so where make test's time
# goes is in its log (docs/details/TESTING.md §1).
#
# Run by: make test (mk/tests.mk). Tested by: scripts/test/suite/steps.sh.
set -u
file=${OC_STEP_TIMES:-build/step-times}
now_ms() { echo $(( $(date +%s%N) / 1000000 )); }
secs() { printf '%d.%d' $(( $1 / 1000 )) $(( $1 % 1000 / 100 )); }

if [ "${1:-}" = --start ]; then   # a new run: no steps yet
    mkdir -p "$(dirname "$file")"
    : > "$file"
    exit 0
fi

if [ "${1:-}" = --report ]; then
    [ -f "$file" ] || exit 0
    sum=0
    echo "step times:"
    while read -r name ms; do
        printf '  %7ss  %s\n' "$(secs "$ms")" "$name"
        sum=$(( sum + ms ))
    done < <(sort -k2,2nr "$file")
    if [ -n "${OC_STEP_T0:-}" ]; then
        total=$(( $(now_ms) - OC_STEP_T0 ))
        rest=$(( total - sum ))
        [ "$rest" -gt 0 ] || rest=0
        printf '  %7ss  the build\n' "$(secs "$rest")"
        printf '%ss in all\n' "$(secs "$total")"
    fi
    exit 0
fi

name=${1:?usage: step.sh <name> <command...> | --report}
shift
t0=$(now_ms)
"$@"
rc=$?
ms=$(( $(now_ms) - t0 ))
mkdir -p "$(dirname "$file")"
echo "$name $ms" >> "$file"
echo "step $name: $(secs "$ms")s"
exit "$rc"
