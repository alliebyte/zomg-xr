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

# ZOMG_XR=OFF drops the dev XR spike (no OpenXR headers needed). Default ON. Case-insensitive, and accepts the
# usual CMake spellings (on/off, 1/0, true/false, yes/no).
XR_UC="$(printf '%s' "${ZOMG_XR:-ON}" | tr '[:lower:]' '[:upper:]')"
case "$XR_UC" in
  ON|1|TRUE|YES|Y) XR=ON ;;
  OFF|0|FALSE|NO|N) XR=OFF ;;
  *) echo "build_native.sh: ZOMG_XR must be ON or OFF (got '${ZOMG_XR}')"; exit 1 ;;
esac
XR_INCLUDE=""
if [ "$XR" = "ON" ]; then
  # Re-verifies the cached loader and headers against the pinned hashes (never downloads).
  XR_CACHE="$(python3 -I "$ROOT/tools/openxr_loader.py" --check)" || {
    echo "build_native.sh: the OpenXR cache is missing or doesn't match the pinned AAR."
    echo "  fix: python3 tools/openxr_loader.py   (or build without the XR spike: ZOMG_XR=OFF tools/build_native.sh)"
    exit 1
  }
  XR_INCLUDE="$XR_CACHE/include"
fi

cmake -S "$ROOT/native" -B "$ROOT/build/cmake" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-32 -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DZOMG_DEV_HOTLOAD="$HOTLOAD" -DZOMG_DEV_AUTOROUND="$AUTOROUND" \
  -DZOMG_XR="$XR" -DZOMG_OPENXR_INCLUDE="$XR_INCLUDE"
cmake --build "$ROOT/build/cmake"

mkdir -p "$ROOT/build/native"
find "$ROOT/build/cmake" -name 'libmain.so' -o -name 'libzomg.so' -o -name 'libshadowhook.so' -o -name 'libshadowhook_nothing.so' | while read -r f; do
  cp "$f" "$ROOT/build/native/"
done
ls -la "$ROOT/build/native"
