#!/usr/bin/env bash
# Dev hot-load: push build/native/libzomg.so to the app's external files dir, enable the
# proxy's hotload property and relaunch the game. No reinstall needed. Needs a build with
# ZOMG_DEV_HOTLOAD=ON (the default) already installed.
#
# usage: ANDROID_SERIAL=<quest serial> tools/hotload.sh
#
# Only overwrites /sdcard/Android/data/<pkg>/files/zomg/libzomg.so on the device (and creates
# its folder if missing). Revert to the bundled library with:
#   adb -s $ANDROID_SERIAL shell setprop debug.zomg.hotload 0
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[ -n "${ANDROID_SERIAL:-}" ] || { echo "ANDROID_SERIAL is not set (BlueStacks is also attached); see 'adb devices -l' for model:Quest_3"; exit 1; }
PKG=com.ninjakiwi.bloonstd6
ACTIVITY=com.unity3d.player.UnityPlayerActivity
LIB="$ROOT/build/native/libzomg.so"
DEST_DIR=/sdcard/Android/data/$PKG/files/zomg
[ -f "$LIB" ] || { echo "missing $LIB; run tools/build_native.sh"; exit 1; }

adb shell "[ -d /sdcard/Android/data/$PKG/files ]" || { echo "app files dir missing: install and launch the game once first"; exit 1; }
adb shell "mkdir -p $DEST_DIR"
adb push "$LIB" "$DEST_DIR/libzomg.so"
adb shell setprop debug.zomg.hotload 1
adb shell am force-stop $PKG
adb shell am start -n "$PKG/$ACTIVITY"
echo "launched; watch: adb -s \$ANDROID_SERIAL logcat -s zomg zomg-proxy"
