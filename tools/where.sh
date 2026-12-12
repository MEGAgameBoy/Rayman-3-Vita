#!/bin/sh
# Print the guest call stack of every guest thread of a running r3vita build.
# Each f_XXXXXXXX frame is the recompiled guest function at that address.
#   usage: tools/where.sh [process-name]      (default: r3vita_headless)
# Needs gdb. Run the game in another terminal first.
NAME=${1:-r3vita_headless}
PID=$(pgrep -x "$NAME" | head -1)
[ -z "$PID" ] && { echo "no running $NAME"; exit 1; }
gdb -p "$PID" -batch -ex "set pagination off" -ex "thread apply all bt 24" 2>/dev/null |
  grep -E "^Thread|^#" |
  sed -E 's/ \(c=0x[0-9a-f]+[^)]*\)//; s/ at [^ ]+$//; s/0x[0-9a-f]+ in //' |
  grep -vE "futex|sem_wait|sem_timedwait|clock_nanosleep|nanosleep|usleep|clone3|start_thread|thread_tramp|timer_thread|libc_start"
