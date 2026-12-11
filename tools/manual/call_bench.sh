#!/usr/bin/env bash
# Call capacity benchmark (REQ-305, CALLS.md §9). Starts a local daemon in
# development mode, fills one call with the call_load client at each size, and
# reports what the daemon spent over the hold -- its CPU and its peak resident
# memory, and the relay's datagrams and bytes per second in and out (the
# relay's traffic, which a development daemon logs during calls) -- beside what
# call_load measured: each join's rekey time, and the loss and jitter the
# participants heard. Everything is torn down at the end.
#
# PROFILE=lean runs the daemon in a systemd user scope with the lean profile's
# ceiling (DEVELOPMENT.md: 256 MB, no swap, one CPU); the default is this
# machine as it is. The clients run outside it either way.
#
# Usage: tools/manual/call_bench.sh [sizes...]     (default: 10 20 32)
#   HOLD=<seconds> (60)  SHARE=<k> (1)  CAMERAS=<k> (0)  CHURN=<seconds> (15)  PROFILE=lean|host (host)
set -uo pipefail
cd "$(dirname "$0")/../.."
export OPENCHIME_MODE=development        # the fixture's users, OPENCHIME_DEV_* read
export OPENCHIME_DEV_CAPTURE=synthetic   # call_load's screens and cameras

SIZES=("$@"); [ ${#SIZES[@]} -eq 0 ] && SIZES=(10 20 32)
HOLD=${HOLD:-60}; SHARE=${SHARE:-1}; CAMERAS=${CAMERAS:-0}; CHURN=${CHURN:-15}; PROFILE=${PROFILE:-host}
NUSERS=32
PROTO_PORT=19443; HEALTH_PORT=19080

echo "Building the daemon and call_load..."
make -s build/openchimed build/manual/call_load || exit 1

WORK="$(mktemp -d)"
DAEMON_PID=""; SCOPE=""
cleanup() {
  [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null
  [ -n "$SCOPE" ] && systemctl --user stop "$SCOPE" 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

USERS=""; for i in $(seq 0 $((NUSERS-1))); do USERS+="caller$i:callerpw:member,"; done; USERS=${USERS%,}

ENV=(OPENCHIME_MODE=development OPENCHIME_DATA_DIR="$WORK/data"
     OPENCHIME_PORT="$PROTO_PORT" OPENCHIME_HEALTH_PORT="$HEALTH_PORT"
     OPENCHIME_DEV_CONNS_PER_IP=0 OPENCHIME_DEV_SEND_RATE=0 OPENCHIME_DEV_CALL_MAX=32
     OPENCHIME_DEV_USERS="$USERS")
if [ "$PROFILE" = lean ]; then
  SCOPE="openchime-call-bench-$$.scope"
  systemd-run --user --scope --unit="$SCOPE" -p MemoryMax=256M -p MemorySwapMax=0 -p CPUQuota=100% \
    -- env "${ENV[@]}" build/openchimed > "$WORK/daemon.log" 2>&1 &
else
  env "${ENV[@]}" build/openchimed > "$WORK/daemon.log" 2>&1 &
fi
LAUNCH=$!

echo "Bootstrapping $NUSERS users and starting the listener..."
for _ in $(seq 1 600); do
  grep -q "netloop: listening" "$WORK/daemon.log" 2>/dev/null && break
  kill -0 "$LAUNCH" 2>/dev/null || { echo "daemon exited early:"; cat "$WORK/daemon.log"; exit 1; }
  sleep 0.2
done
DAEMON_PID=$LAUNCH   # env and a scope both exec the daemon: the same process

TICKS=$(getconf CLK_TCK)
cpu_ticks() { awk '{print $14 + $15}' "/proc/$DAEMON_PID/stat" 2>/dev/null || echo 0; }
rss_kb()    { awk '/^VmRSS:/{print $2}' "/proc/$DAEMON_PID/status" 2>/dev/null || echo 0; }
# The relay's traffic in the daemon's log from line $1 on: "<ms> <in dg> <in B> <out dg> <out B>".
traffic() {
  tail -n +"$1" "$WORK/daemon.log" | sed -n \
    's/.*relay traffic at \([0-9]*\) ms: in \([0-9]*\) datagrams \([0-9]*\) bytes, out \([0-9]*\) datagrams \([0-9]*\) bytes.*/\1 \2 \3 \4 \5/p'
}

printf '\nProfile: %s; hold %ss; %s sharing a screen, %s cameras; the last participant rejoins every %ss.\n' \
  "$PROFILE" "$HOLD" "$SHARE" "$CAMERAS" "$CHURN"
FAILED=0
for N in "${SIZES[@]}"; do
  OUT="$WORK/load_$N.txt"; ERR="$WORK/load_$N.err"
  build/manual/call_load 127.0.0.1 "$PROTO_PORT" "$N" "$HOLD" caller callerpw \
    share="$SHARE" cameras="$CAMERAS" churn="$CHURN" >"$OUT" 2>"$ERR" &
  LP=$!
  until grep -q "the hold begins" "$ERR" 2>/dev/null || ! kill -0 $LP 2>/dev/null; do sleep 0.1; done
  FROM=$(( $(wc -l < "$WORK/daemon.log") + 1 ))
  C0=$(cpu_ticks); T0=$(date +%s.%N); PEAK=$(rss_kb)
  while kill -0 $LP 2>/dev/null; do r=$(rss_kb); [ "$r" -gt "$PEAK" ] && PEAK=$r; sleep 0.5; done
  wait $LP; RC=$?
  C1=$(cpu_ticks); T1=$(date +%s.%N)
  CPU=$(awk -v a="$C0" -v b="$C1" -v t0="$T0" -v t1="$T1" -v hz="$TICKS" 'BEGIN{printf "%.0f", 100*(b-a)/hz/(t1-t0)}')
  RATES=$(traffic "$FROM" | awk 'NR==1{m=$1;a=$2;b=$3;c=$4;d=$5} {M=$1;A=$2;B=$3;C=$4;D=$5}
    END{ if (NR<2 || M==m) { print "n/a"; exit }
         s=(M-m)/1000; printf "in %.0f pkt/s %.0f kB/s, out %.0f pkt/s %.0f kB/s", (A-a)/s, (B-b)/s/1000, (C-c)/s, (D-d)/s/1000 }')
  printf '\n== %s participants\n' "$N"
  printf '  daemon: cpu %s%%, peak rss %.1f MB\n' "$CPU" "$(awk -v k="$PEAK" 'BEGIN{print k/1024}')"
  printf '  relay:  %s\n' "$RATES"
  printf '  call_load: %s\n' "$(cat "$OUT")"
  if [ "$RC" -ne 0 ]; then
    FAILED=1
    echo "  call_load failed (exit $RC):"; sed 's/^/    /' "$ERR"
  fi
  sleep 3   # the call ends and its seats are let go before the next
done
[ "$FAILED" -eq 0 ] || { echo "call_bench: a run failed; its numbers are not a measurement" >&2; exit 1; }
