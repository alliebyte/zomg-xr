#!/usr/bin/env bash
# Build libmain.so (proxy), libzomg.so and libshadowhook.so for arm64 Android.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${ANDROID_NDK:-/opt/homebrew/share/android-ndk}"
[ -f "$NDK/build/cmake/android.toolchain.cmake" ] || { echo "NDK not found at $NDK (set ANDROID_NDK)"; exit 1; }

# ZOMG_DEV_HOTLOAD=OFF drops the proxy's dev hot-load code (player builds). Default ON.
HOTLOAD="${ZOMG_DEV_HOTLOAD:-ON}"
# ZOMG_DEV_AUTOROUND=OFF drops the dev auto-round driver and probes (player builds). Default ON.
AUTOROUND="${ZOMG_DEV_AUTOROUND:-ON}"

cmake -S "$ROOT/native" -B "$ROOT/build/cmake" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-32 -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DZOMG_DEV_HOTLOAD="$HOTLOAD" -DZOMG_DEV_AUTOROUND="$AUTOROUND"
cmake --build "$ROOT/build/cmake"

mkdir -p "$ROOT/build/native"
find "$ROOT/build/cmake" -name 'libmain.so' -o -name 'libzomg.so' -o -name 'libshadowhook.so' -o -name 'libshadowhook_nothing.so' | while read -r f; do
  cp "$f" "$ROOT/build/native/"
done
ls -la "$ROOT/build/native"
