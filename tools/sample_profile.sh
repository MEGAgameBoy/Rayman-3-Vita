#!/bin/sh
# Poor man's sampling profiler for a running r3vita build (needs gdb).
# Takes N stack samples of the guest thread that is running (the one not
# parked in a semaphore wait) and prints the most frequent functions, both as
# the innermost frame and anywhere on the stack (inclusive).
#   usage: tools/sample_profile.sh [samples] [process-name]
N=${1:-40}
NAME=${2:-r3vita_headless}
PID=$(pgrep -x "$NAME" | head -1)
[ -z "$PID" ] && { echo "no running $NAME"; exit 1; }
OUT=$(mktemp)
i=0
while [ $i -lt "$N" ]; do
  gdb -p "$PID" -batch -ex "set pagination off" -ex "thread apply all bt 30" 2>/dev/null |
    awk '/^Thread/{if (blk != "" && blk !~ /sema_wait|futex|nanosleep|clock_nanosleep/) print blk "\n--"; blk=""; next}
         /^#/{blk = blk "\n" $0}
         END{if (blk != "" && blk !~ /sema_wait|futex|nanosleep|clock_nanosleep/) print blk "\n--"}' >> "$OUT"
  i=$((i + 1))
  sleep 0.5
done
echo "== innermost frames"
awk '/^#0/{for (k = 1; k <= NF; k++) if ($k ~ /^[A-Za-z_][A-Za-z0-9_]*$/ && $k != "in") {print $k; break}}' "$OUT" |
  sort | uniq -c | sort -rn | head -25
echo "== inclusive (any frame)"
awk '/^#/{for (k = 1; k <= NF; k++) if ($k ~ /^[A-Za-z_][A-Za-z0-9_]*$/ && $k != "in" && $k != "from" && $k != "at") {print $k; break}}' "$OUT" |
  sort | uniq -c | sort -rn | head -40
rm -f "$OUT"
