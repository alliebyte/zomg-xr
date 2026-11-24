#!/usr/bin/env bash
# Copy a user's BTD6 asset cache (Unity's UnityCache folder) onto the Quest so the
# game doesn't re-download ~850 MB after every reinstall.
#
# usage: tools/push_assets.sh <folder containing UnityCache> [adb serial]
#
# The game must have been launched once after install (so it owns its data folder).
# adb push can't create nested folders under Android/data, so we push one tar to
# /data/local/tmp and unpack it on the device.
set -euo pipefail
SRC="${1:?usage: $0 <folder containing UnityCache> [adb serial]}"
[ -n "${2:-}" ] && export ANDROID_SERIAL="$2"
PKG=com.ninjakiwi.bloonstd6
DEST=/sdcard/Android/data/$PKG/files
[ -d "$SRC/UnityCache/Shared" ] || { echo "no UnityCache/Shared in $SRC"; exit 1; }

adb shell "[ -d $DEST ]" || { echo "$DEST missing: launch the game once first"; exit 1; }
adb shell am force-stop $PKG

TAR="$(mktemp -t unitycache).tar"
trap 'rm -f "$TAR"' EXIT
COPYFILE_DISABLE=1 tar -cf "$TAR" --no-xattrs -C "$SRC" UnityCache
adb push "$TAR" /data/local/tmp/unitycache.tar
adb shell "rm -rf $DEST/UnityCache && cd $DEST && tar -xf /data/local/tmp/unitycache.tar \
  && rm /data/local/tmp/unitycache.tar && chmod -R a+rwX $DEST/UnityCache \
  && echo \"pushed \$(ls $DEST/UnityCache/Shared | wc -l) cache entries, \$(du -sh $DEST/UnityCache | cut -f1)\""
