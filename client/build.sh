#!/usr/bin/env bash
# Build the Silo Android TV client with the onn-silo-fel patch applied.
# Needs: JDK 21, Android SDK (platform 36 + build-tools), git. No server changes.
#   bash client/build.sh            # latest main of Silo-Server/silo-android
#   bash client/build.sh <commit>   # a specific commit/tag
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

# Report the real version instead of the unstamped local default (0.0.0 / build 0).
# Taken from the nearest release tag (vX.Y.Z-beta.B, vX.Y.Z-rc.B, vX.Y.Z+B or vX.Y.Z).
# Override with SILO_VERSION_NAME / SILO_BUILD_NUMBER. The release channel stays "sideload".
git fetch -q --tags origin 2>/dev/null || true
if [ -z "${SILO_VERSION_NAME:-}" ] || [ -z "${SILO_BUILD_NUMBER:-}" ]; then
  TAG="$(git describe --tags --abbrev=0 --match 'v[0-9]*' 2>/dev/null || git tag --list 'v*' --sort=-creatordate | head -1)"
  if [[ "$TAG" =~ ^v([0-9]+\.[0-9]+\.[0-9]+)(-(beta|rc)\.([0-9]+))?(\+([0-9]+))?$ ]]; then
    : "${SILO_VERSION_NAME:=${BASH_REMATCH[1]}}"
    : "${SILO_BUILD_NUMBER:=${BASH_REMATCH[6]:-${BASH_REMATCH[4]:-0}}}"
  fi
fi
export SILO_VERSION_NAME="${SILO_VERSION_NAME:-0.0.0}" SILO_BUILD_NUMBER="${SILO_BUILD_NUMBER:-0}"
echo "Reporting version $SILO_VERSION_NAME build $SILO_BUILD_NUMBER (nearest tag: ${TAG:-none})"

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
OUT="$DIST/silo-tv-fel-$SILO_VERSION_NAME-b$SILO_BUILD_NUMBER-$(git rev-parse --short HEAD).apk"
cp "$APK" "$OUT"
echo "Built: $OUT"
