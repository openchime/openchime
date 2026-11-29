#!/usr/bin/env bash
# scripts/test/lib/clean_run.sh <command> [args...]
#
# Runs a build or test command under the rules in docs/details/TESTING.md, "One build
# at a time":
#
#   - One build at a time. Before the command starts, this takes an exclusive
#     lock on one file shared by every checkout on the machine
#     (/tmp/openchime-build.lock); a second run says it is waiting and starts
#     when the first ends. The lock is closed in the command, so nothing the
#     command leaves behind holds it. It is not one of the vendored
#     libraries' own locks (scripts/build/mbedtls.sh), so the two never wait
#     on each other.
#   - Compiles in parallel, as many as the make's job count (scripts/build/
#     jobs.sh); nothing here limits them.
#   - Nothing left running. When the command ends, a process that still
#     carries the mark is named and stopped, wherever it moved itself (a new
#     session included), and the run fails. Interrupted with Ctrl-C or a TERM,
#     the command's process group and whatever else carries the mark are
#     stopped. One marked process is not the command's and is left alone: the
#     container runtime's pause process (below).
#
# Otherwise it exits with the command's own status (130 on INT, 143 on TERM).
# Only processes carrying this run's mark are ever counted or stopped: a
# compile or a daemon a person started themselves is not ours.
#
# Needs: flock, ps, and /proc (Linux), which is where a process's environment
# is read.
# Run by: the Makefile, once for whatever goals were asked (its first lines).
# Tested by: scripts/test/suite/clean_run.sh.
set -uo pipefail
[ $# -gt 0 ] || { echo "usage: scripts/test/lib/clean_run.sh <command> [args...]" >&2; exit 2; }

lock="${OC_CLEAN_RUN_LOCK:-/tmp/openchime-build.lock}"
exec 9>>"$lock" || { echo "clean_run: cannot open the lock $lock" >&2; exit 1; }
if ! flock -n 9; then
  echo "clean_run: another build holds $lock; waiting for it to end" >&2
  flock 9
fi

CMD="$*"
# The mark: given to the command alone, not to this script, so this script's
# own helpers never carry it.
id="$$.$(date +%s%N)"
mark="OC_CLEAN_RUN=$id"

# The pids of this user's processes that carry the mark, one per line. One
# grep over /proc: another user's environment cannot be read and is skipped.
marked() {
  grep -lzxF -- "$mark" /proc/[0-9]*/environ 2>/dev/null | cut -d/ -f3 | sort -n
}

# The container runtime's pause process is the one marked process that is not
# the command's to end. Rootless podman starts it (catatonit -P) with its
# first command, to hold the user's namespace for every podman command after
# it, and leaves it running; started inside a run, it carries the run's mark.
# It is never counted and never stopped.
pause_process() {  # <pid>: whether that is what it is
  local -a argv=()
  mapfile -d '' -t argv 2>/dev/null < "/proc/$1/cmdline" || return 1
  [ "${#argv[@]}" = 2 ] && [ "${argv[0]##*/}" = catatonit ] && [ "${argv[1]}" = -P ]
}

# The marked processes that are the command's: all but that one.
ours() {
  local pid
  for pid in $(marked); do
    pause_process "$pid" || echo "$pid"
  done
}

child=""
status=""
interrupted=0
done_cleaning=0

stop_pids() {  # TERM, a few seconds, then KILL
  local pids="$1" pid
  [ -n "$pids" ] || return 0
  kill -TERM $pids 2>/dev/null
  for _ in $(seq 1 30); do
    local alive=0
    for pid in $pids; do kill -0 "$pid" 2>/dev/null && alive=1; done
    [ "$alive" = 0 ] && return 0
    sleep 0.1
  done
  kill -KILL $pids 2>/dev/null
}

cleanup() {
  [ "$done_cleaning" = 1 ] && return
  done_cleaning=1
  trap '' INT TERM
  local left pid
  if [ "$interrupted" = 0 ]; then
    # The command ended by itself: what it started should have ended too. A
    # moment for a process that is on its way out, then whatever of the
    # command's still carries the mark was left running.
    for _ in $(seq 1 20); do
      left="$(ours)"
      [ -z "$left" ] && break
      sleep 0.1
    done
    if [ -n "$left" ]; then
      echo "clean_run: still running after '$CMD' ended:" >&2
      for pid in $left; do
        printf '  %s %s\n' "$pid" "$(ps -o args= -p "$pid" 2>/dev/null | cut -c1-160)" >&2
      done
      echo "clean_run: stopping them; failing the run" >&2
      status=1
    fi
  fi
  # The command's own group first, so nothing in it starts more work; then
  # whatever else carries the mark (a process that took a session of its own).
  if [ -n "$child" ]; then
    kill -TERM -- "-$child" 2>/dev/null
    for _ in $(seq 1 20); do
      kill -0 -- "-$child" 2>/dev/null || break
      sleep 0.1
    done
    kill -KILL -- "-$child" 2>/dev/null
  fi
  stop_pids "$(ours | tr '\n' ' ')"
}

on_signal() { interrupted=1; status="$1"; cleanup; exit "$1"; }
trap 'on_signal 130' INT
trap 'on_signal 143' TERM
trap 'cleanup; exit "${status:-1}"' EXIT

# Its own process group (job control), so cleanup can stop all of it and
# nothing else; stdin from /dev/null, since a background group cannot read
# the terminal; the lock's descriptor closed, so nothing it leaves behind
# holds the lock; the mark in its environment and in no other.
set -m
OC_CLEAN_RUN="$id" "$@" < /dev/null 9>&- &
child=$!
set +m

wait "$child"
rc=$?
cleanup
status="${status:-$rc}"
[ "$status" = 1 ] && [ "$rc" != 0 ] && [ "$rc" -lt 128 ] && status=$rc
exit "$status"
