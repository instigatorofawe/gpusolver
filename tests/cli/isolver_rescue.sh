#!/bin/sh
# isolver: when the save fails after the solve (here the output directory is removed while solving), the
# solve goes to the temporary directory instead and the command exits 1.
#   isolver_rescue.sh <isolver> <river spot> <work dir>
set -u
ISOLVER=$1
SPOT=$2
W=$3/rescue
rm -rf "$W"
mkdir -p "$W/out" "$W/tmp"

TMPDIR="$W/tmp" "$ISOLVER" solve "$SPOT" -o "$W/out/x.isol" --backend cpu --threads 2 --target 0 \
  --max-seconds 120 2>"$W/log" &
pid=$!
i=0
until grep -q '^Solving: ' "$W/log" 2>/dev/null; do
  i=$((i + 1))
  if [ $i -gt 600 ] || ! kill -0 $pid 2>/dev/null; then
    echo "solve did not start"; cat "$W/log"; kill $pid 2>/dev/null; exit 1
  fi
  sleep 0.1
done
rm -rf "$W/out"
kill -INT $pid
wait $pid
rc=$?
cat "$W/log"
if [ $rc -ne 1 ]; then echo "exit $rc, expected 1"; exit 1; fi
grep -q "error: save $W/out/x.isol" "$W/log" || { echo "no save error"; exit 1; }
grep -q 'saved the solve to ' "$W/log" || { echo "no rescue note"; exit 1; }
set -- "$W"/tmp/isolver-*-x.isol
[ -s "$1" ] || { echo "no rescued file in $W/tmp"; ls -la "$W/tmp"; exit 1; }
"$ISOLVER" info "$1" >/dev/null || { echo "info failed on the rescued file"; exit 1; }
echo "ok: the failed save went to $1"
