#!/bin/sh
# Builds DocViewingProbe.app and opens a 1 GB .isol (and a 256 MB positive control) through Launch Services.
#   run_probe.sh <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?work dir}
mkdir -p "$work"
app="$work/DocViewingProbe.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
cp "$here/Info.plist" "$app/Contents/Info.plist"
swiftc -O -parse-as-library -swift-version 6 -target arm64-apple-macos26.0 \
  "$here/DocViewingProbe.swift" -o "$app/Contents/MacOS/DocViewingProbe"
codesign -s - --force "$app" >/dev/null 2>&1 || true
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$app"
python3 -I "$here/make_isol.py" "$work/big.isol" $((1024 * 1024 * 1024))
python3 -I "$here/make_isol.py" "$work/control.isol" $((256 * 1024 * 1024))
log="$work/probe.jsonl"
rm -f "$log"
for f in big.isol control.isol; do
  open -W -n --env ISOLVER_PROBE_LOG="$log" -a "$app" "$work/$f"
done
cat "$log"
# Do not leave the probe registered as the owner of .isol files, nor 1.25 GB of test data.
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -u "$app"
rm -f "$work/big.isol" "$work/control.isol"
