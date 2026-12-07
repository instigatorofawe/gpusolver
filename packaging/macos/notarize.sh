#!/usr/bin/env bash
# macOS notarization script for a CPack-produced iSolver .zip archive.
#
# Flow: cpack -> unpack staged archive -> sign/verify staged iSolver.app (& bin/isolver) ->
#       notarize -> staple iSolver.app -> re-zip.
#
# Why this runs AFTER cpack (not on build/gui/iSolver.app before cpack):
#   cpack's install step runs install_name_tool and re-signs the staged bundle, which changes
#   its code directory hash and would invalidate any notarization done prior to cpack.
#
# Prerequisites (requires an Apple Developer Program membership):
#   1. Install a "Developer ID Application: <Name> (<TEAMID>)" certificate in your login keychain.
#   2. Store App Store Connect credentials in the keychain once:
#        xcrun notarytool store-credentials "isolver-notary" \
#          --apple-id "<APPLE_ID>" \
#          --team-id "<TEAM_ID>" \
#          --password "<APP_SPECIFIC_PASSWORD>"
#   3. Configure, build, and package with portable arch + Developer ID + Hardened Runtime:
#        cmake --preset macos -B build/gui -G Ninja \
#          -DGPUSOLVER_BUILD_GUI=ON \
#          -DGPUSOLVER_NATIVE=OFF -DGPUSOLVER_PORTABLE_ARCH=auto \
#          -DGPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: <Name> (<TEAMID>)" \
#          -DGPUSOLVER_CODESIGN_HARDENED_RUNTIME=ON
#        cmake --build build/gui --target isolver_gui isolver
#        tools/packaging/rust_notices.sh build/gui
#        cpack --config build/gui/CPackConfig.cmake -G ZIP -B build/gui/dist
#   4. Notarize, staple, and re-zip the CPack archive:
#        GPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: <Name> (<TEAMID>)" \
#        GPUSOLVER_NOTARY_PROFILE="isolver-notary" \
#        ./packaging/macos/notarize.sh build/gui/dist/iSolver-0.1.0-macOS-arm64.zip
#
# Notes:
#   - Ad-hoc signatures ("-") cannot be notarized; Apple requires a Developer ID Application
#     certificate, --options runtime (Hardened Runtime), and a secure timestamp (--timestamp).
#   - Pass an optional second argument [output.zip] to write to a separate path instead of
#     replacing the input archive in place.

set -euo pipefail

ZIP_PATH="${1:-}"
OUT_ZIP="${2:-$ZIP_PATH}"
IDENTITY="${GPUSOLVER_CODESIGN_IDENTITY:-}"
PROFILE="${GPUSOLVER_NOTARY_PROFILE:-}"

if [[ -z "$ZIP_PATH" || ! -f "$ZIP_PATH" ]]; then
  echo "usage: GPUSOLVER_CODESIGN_IDENTITY='Developer ID Application: ...' \\" >&2
  echo "       GPUSOLVER_NOTARY_PROFILE='isolver-notary' \\" >&2
  echo "       $0 /path/to/iSolver-*.zip [output.zip]" >&2
  exit 2
fi

if [[ -z "$IDENTITY" || "$IDENTITY" == "-" ]]; then
  echo "notarize.sh: GPUSOLVER_CODESIGN_IDENTITY must be a Developer ID Application identity (not ad-hoc '-')." >&2
  echo "See the header of $0 for setup steps." >&2
  exit 1
fi

if [[ -z "$PROFILE" ]]; then
  echo "notarize.sh: GPUSOLVER_NOTARY_PROFILE is unset (create one with 'xcrun notarytool store-credentials')." >&2
  echo "See the header of $0 for setup steps." >&2
  exit 1
fi

STAGE_DIR="$(mktemp -d -t isolver-notary.XXXXXX)"
trap 'rm -rf "$STAGE_DIR"' EXIT

echo "==> Unpacking $ZIP_PATH into $STAGE_DIR..."
ditto -x -k "$ZIP_PATH" "$STAGE_DIR"

STAGED_APP="$(find "$STAGE_DIR" -maxdepth 2 -name "iSolver.app" -type d | head -n 1)"
if [[ -z "$STAGED_APP" || ! -d "$STAGED_APP" ]]; then
  echo "notarize.sh: iSolver.app not found inside $ZIP_PATH" >&2
  exit 1
fi
STAGED_TOP="$(dirname "$STAGED_APP")"
STAGED_CLI="$STAGED_TOP/bin/isolver"

echo "==> Signing staged artifacts with Hardened Runtime and timestamp..."
if [[ -f "$STAGED_CLI" ]]; then
  codesign --force --options runtime --timestamp --sign "$IDENTITY" "$STAGED_CLI"
  codesign --verify --strict --verbose=2 "$STAGED_CLI"
fi
codesign --force --deep --options runtime --timestamp --sign "$IDENTITY" "$STAGED_APP"
codesign --verify --deep --strict --verbose=2 "$STAGED_APP"

SUBMIT_ZIP="$STAGE_DIR/submit.zip"
echo "==> Creating notarization submission archive..."
ditto -c -k --keepParent "$STAGED_TOP" "$SUBMIT_ZIP"

echo "==> Submitting to Apple notary service (profile: $PROFILE)..."
xcrun notarytool submit "$SUBMIT_ZIP" --keychain-profile "$PROFILE" --wait

echo "==> Stapling notarization ticket to $STAGED_APP..."
xcrun stapler staple "$STAGED_APP"

echo "==> Verifying Gatekeeper acceptance..."
codesign --verify --deep --strict --verbose=2 "$STAGED_APP"
spctl -a -vv -t execute "$STAGED_APP"

OUT_TMP="${OUT_ZIP}.notarized.$$"
echo "==> Re-zipping stapled package to $OUT_ZIP..."
ditto -c -k --keepParent "$STAGED_TOP" "$OUT_TMP"
mv "$OUT_TMP" "$OUT_ZIP"
echo "Done: $OUT_ZIP contains signed, notarized, and stapled iSolver.app."
