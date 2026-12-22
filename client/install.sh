#!/usr/bin/env bash
# Install the patched Silo TV client over adb. Same app ID, but a different
# signing key than the stock build, so the stock app must be uninstalled first
# (its local login and downloads are lost; the server account is not).
set -euo pipefail
APK="${1:-$(ls -t "$(cd "$(dirname "$0")" && pwd)"/dist/silo-tv-fel-*.apk | head -1)}"
echo "APK: $APK"
adb get-state >/dev/null
if adb install -r "$APK" 2>&1 | tee /tmp/silo-install.log | grep -q Success; then echo "installed (upgrade)"; exit 0; fi
if grep -q "UPDATE_INCOMPATIBLE\|signatures do not match\|VERSION_DOWNGRADE" /tmp/silo-install.log; then
  echo "Installed Silo has a different signature or newer version code; uninstalling it first."
  adb uninstall org.siloserver.silo
  adb install "$APK"
else
  cat /tmp/silo-install.log; exit 1
fi
