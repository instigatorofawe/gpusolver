#!/bin/sh
# isolver signals: SIGINT stops the solve at the next batch boundary and still saves (exit 0); a second
# signal, here a SIGTERM right after the SIGINT, ends the process without saving.
#   isolver_sigint.sh <isolver> <river spot> <work dir>
set -u
ISOLVER=$1
SPOT=$2
W=$3/sigint
rm -rf "$W"
mkdir -p "$W"

# start_solve <output>: starts a solve in the background (pid in $pid, log in $W/log) and waits until it
# runs ("Solving:" follows Go), at most 60 s. Target 0 never stops on accuracy; the 120 s limit only bounds a
# broken run.
start_solve() {
  "$ISOLVER" solve "$SPOT" -o "$1" --backend cpu --threads 2 --target 0 --max-seconds 120 2>"$W/log" &
  pid=$!
  i=0
  until grep -q '^Solving: ' "$W/log" 2>/dev/null; do
    i=$((i + 1))
    if [ $i -gt 600 ] || ! kill -0 $pid 2>/dev/null; then
      echo "solve did not start"; cat "$W/log"; kill $pid 2>/dev/null; exit 1
    fi
    sleep 0.1
  done
  sleep 1
}

start_solve "$W/out.isol"
kill -INT $pid
wait $pid
rc=$?
cat "$W/log"
if [ $rc -ne 0 ]; then echo "exit $rc, expected 0"; exit 1; fi
grep -q 'interrupted: stopping' "$W/log" || { echo "no interrupt note"; exit 1; }
grep -q '^Stopped: user' "$W/log" || { echo "not stopped by the user"; exit 1; }
[ -s "$W/out.isol" ] || { echo "no solution file"; exit 1; }
"$ISOLVER" info "$W/out.isol" >/dev/null || { echo "info failed on the saved file"; exit 1; }
echo "ok: SIGINT stopped and saved"

# Two different signals back to back (they cannot merge into one pending signal): the second ends the
# process with its default action, whichever arrives first. Nothing is saved.
start_solve "$W/quit.isol"
kill -INT $pid
kill -TERM $pid
wait $pid
rc=$?
cat "$W/log"
if [ $rc -ne 130 ] && [ $rc -ne 143 ]; then echo "exit $rc, expected 130 or 143 (killed by the signal)"; exit 1; fi
[ ! -e "$W/quit.isol" ] || { echo "a second signal still saved"; exit 1; }
echo "ok: SIGINT then SIGTERM quit without saving"
