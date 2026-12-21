#!/bin/bash
# Runs inside the DUMB container (as root). Stops the stock Silo and waits for it to exit.
pid=$(pgrep -x silo | head -1)
[ -n "$pid" ] || exit 0
kill -TERM $pid
for i in $(seq 1 90); do kill -0 $pid 2>/dev/null || break; sleep 1; done
kill -0 $pid 2>/dev/null && { echo "stock Silo did not exit"; exit 4; }
sleep 2
exit 0
