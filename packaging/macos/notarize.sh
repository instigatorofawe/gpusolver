#!/usr/bin/env bash
# macOS notarization hook for iSolver.app (NOT run by default; ad-hoc signing is the default).
#
# Prerequisites (requires an Apple Developer Program membership):
#   1. Install a "Developer ID Application: <Name> (<TEAMID>)" certificate in your login keychain.
#   2. Create an App Store Connect API key or app-specific password and store it in the keychain once:
#        xcrun notarytool store-credentials "isolver-notary" \
#          --apple-id "<APPLE_ID>" \
#          --team-id "<TEAM_ID>" \
#          --password "<APP_SPECIFIC_PASSWORD>"
#   3. Configure and build iSolver with your Developer ID and hardened runtime enabled:
#        cmake --preset macos -B build/gui -G Ninja \
#          -DGPUSOLVER_BUILD_GUI=ON \
#          -DGPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: <Name> (<TEAMID>)" \
#          -DGPUSOLVER_CODESIGN_HARDENED_RUNTIME=ON
#        cmake --build build/gui --target isolver_gui isolver
#   4. Run this script against the built bundle:
#        GPUSOLVER_CODESIGN_IDENTITY="Developer ID Application: <Name> (<TEAMID>)" \
#        GPUSOLVER_NOTARY_PROFILE="isolver-notary" \
#        ./packaging/macos/notarize.sh build/gui/iSolver.app
#
# Notes:
#   - Ad-hoc signatures ("-") cannot be notarized; Apple requires a Developer ID Application
#     certificate, --options runtime (Hardened Runtime), and a secure timestamp (--timestamp).
#   - This script re-signs with hardened runtime + timestamp, zips the .app with ditto, submits to
#     Apple's notary service with `xcrun notarytool submit --wait`, staples the ticket to the .app,
#     and verifies with `codesign --verify` and `spctl -a -vv`.

set -euo pipefail

APP_PATH="${1:-}"
IDENTITY="${GPUSOLVER_CODESIGN_IDENTITY:-}"
PROFILE="${GPUSOLVER_NOTARY_PROFILE:-}"

if [[ -z "$APP_PATH" || ! -d "$APP_PATH" ]]; then
  echo "usage: GPUSOLVER_CODESIGN_IDENTITY='Developer ID Application: ...' \\" >&2
  echo "       GPUSOLVER_NOTARY_PROFILE='isolver-notary' \\" >&2
  echo "       $0 /path/to/iSolver.app" >&2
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

echo "==> Signing $APP_PATH with Hardened Runtime and timestamp..."
codesign --force --deep --options runtime --timestamp --sign "$IDENTITY" "$APP_PATH"
codesign --verify --deep --strict --verbose=2 "$APP_PATH"

STAGE_ZIP="$(mktemp -t isolver-notary.XXXXXX).zip"
trap 'rm -f "$STAGE_ZIP"' EXIT

echo "==> Creating notarization archive $STAGE_ZIP..."
ditto -c -k --keepParent "$APP_PATH" "$STAGE_ZIP"

echo "==> Submitting to Apple notary service (profile: $PROFILE)..."
xcrun notarytool submit "$STAGE_ZIP" --keychain-profile "$PROFILE" --wait

echo "==> Stapling notarization ticket..."
xcrun stapler staple "$APP_PATH"

echo "==> Verifying Gatekeeper acceptance..."
spctl -a -vv -t execute "$APP_PATH"
echo "Done: $APP_PATH is signed, notarized, and stapled."
