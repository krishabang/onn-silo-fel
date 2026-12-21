#!/usr/bin/env bash
# Build the Silo Android TV client with the onn-silo-fel patch applied.
# Needs: JDK 21, Android SDK (platform 36 + build-tools), git. No server changes.
#   ./client/build.sh            # latest main of Silo-Server/silo-android
#   ./client/build.sh <commit>   # a specific commit/tag
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$HERE/work"; DIST="$HERE/dist"
REF="${1:-main}"
mkdir -p "$WORK" "$DIST"

# Find JDK 21 (Homebrew keg-only install is not on PATH by default).
for J in "${JAVA_HOME:-}" /opt/homebrew/opt/openjdk@21 /usr/local/opt/openjdk@21 \
         "$(/usr/libexec/java_home -v 21 2>/dev/null || true)"; do
  if [ -n "$J" ] && [ -x "$J/bin/java" ] && "$J/bin/java" -version 2>&1 | grep -q 'version "21'; then
    export JAVA_HOME="$J"; export PATH="$J/bin:$PATH"; break
  fi
done
java -version 2>&1 | grep -q 'version "21' || { echo "JDK 21 required (brew install openjdk@21)"; exit 1; }
for A in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" /opt/homebrew/share/android-commandlinetools "$HOME/Library/Android/sdk"; do
  if [ -n "$A" ] && [ -d "$A/platforms/android-36" ]; then ANDROID_HOME="$A"; break; fi
done
[ -d "${ANDROID_HOME:-/nonexistent}/platforms/android-36" ] || { echo "Android SDK platform 36 not found (sdkmanager \"platforms;android-36\")"; exit 1; }
export ANDROID_HOME

if [ ! -d "$WORK/silo-android/.git" ]; then
  git clone https://github.com/Silo-Server/silo-android "$WORK/silo-android"
fi
cd "$WORK/silo-android"
git reset -q --hard; git clean -qfd
git fetch -q origin "$REF" 2>/dev/null || git fetch -q origin
git checkout -q FETCH_HEAD 2>/dev/null || git checkout -q "$REF"
echo "Silo client commit: $(git rev-parse --short HEAD)"

git apply --check "$HERE/onn-silo-fel-client.patch" || {
  echo "PATCH DOES NOT APPLY to this Silo version. The two files it touches changed:"
  echo "  SiloPlayerFactory.kt (dolbyVisionMode = when {...})"
  echo "  DolbyVisionTransformQuarantine.kt"
  exit 2; }
git apply "$HERE/onn-silo-fel-client.patch"

echo "sdk.dir=$ANDROID_HOME" > local.properties
# The project default (2 GB) is too small for R8 on the TV app; override it.
./gradlew --no-daemon :androidTvApp:assembleRelease \
  -Dorg.gradle.jvmargs="-Xmx6g -XX:MaxMetaspaceSize=1g -Dfile.encoding=UTF-8" \
  -Pkotlin.daemon.jvmargs="-Xmx3g" \
  -PallowDebugReleaseSigning=true -PsiloReleaseChannel=sideload

APK="$(find androidTvApp/build/outputs/apk/release -name '*universal*release*.apk' | head -1)"
[ -n "$APK" ] || { echo "no universal APK found"; find androidTvApp/build/outputs -name '*.apk'; exit 3; }
OUT="$DIST/silo-tv-fel-$(git rev-parse --short HEAD).apk"
cp "$APK" "$OUT"
echo "Built: $OUT"
