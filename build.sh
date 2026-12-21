#!/usr/bin/env bash
# build.sh: Zygisk libs + Magisk zip -> dist/onn-silo-fel-<version>.zip
# Needs Android NDK r28c: NDK=/path/to/android-ndk-r28c (Linux, macOS or Windows Git Bash).
set -euo pipefail
cd "$(dirname "$0")"
NDK=${NDK:-$HOME/android-ndk/android-ndk-r28c}
TC=""
for h in linux-x86_64 darwin-x86_64 windows-x86_64; do
  [ -d "$NDK/toolchains/llvm/prebuilt/$h/bin" ] && TC=$NDK/toolchains/llvm/prebuilt/$h/bin && break
done
[ -n "$TC" ] || { echo "NDK not found at $NDK (set NDK=...)" >&2; exit 1; }
CXX=$TC/clang++; [ -x "$CXX" ] || CXX=$TC/clang++.exe
VER=$(sed -n 's/^version=//p' module/module.prop | tr -d '\r')
OUT=dist/onn-silo-fel-$VER.zip
B=build; rm -rf $B; mkdir -p $B/zip/zygisk dist
for abi in armeabi-v7a:armv7a-linux-androideabi26 arm64-v8a:aarch64-linux-android26; do
  a=${abi%%:*}; t=${abi#*:}
  "$CXX" --target=$t -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti \
    -ffile-prefix-map="$PWD"=. -static-libstdc++ -Wall -Wno-unused-function -Wl,--gc-sections \
    -Wl,--exclude-libs,ALL -Wl,-s jni/silo_fel.cpp -o $B/zip/zygisk/$a.so -llog -ldl
done
cp module/module.prop lib/libdvfelplay.so $B/zip/
if grep -aqE "/home/|/Users/|$(id -un)" $B/zip/zygisk/*.so; then echo "personal path in binary" >&2; exit 1; fi
rm -f "$OUT"
if command -v zip >/dev/null; then
  (cd $B/zip && zip -qr9 "../../$OUT" .)
else
  PY=""; for c in python3 python; do "$c" -c "" 2>/dev/null && PY=$c && break; done
  [ -n "$PY" ] || { echo "need zip or python" >&2; exit 1; }
  "$PY" - "$B/zip" "$OUT" <<'PYEOF'
import sys, os, zipfile
src, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, _, files in os.walk(src):
        for f in sorted(files):
            full = os.path.join(root, f)
            z.write(full, os.path.relpath(full, src).replace(os.sep, "/"))
PYEOF
fi
ls -la "$OUT"
