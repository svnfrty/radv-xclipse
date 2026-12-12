#!/bin/sh
# Run xtest on the phone against a driver build, over adb. Nothing is installed: the binary and
# the driver go to /data/local/tmp/xtest and xtest dlopens the driver directly.
#
# usage: tools/xtest/run.sh [driver.zip|vulkan.radeon.so] [xtest args...]
#   default driver: the newest dist/radv-xclipse-*.zip that is not a variant build.
#   xtest args: -v (details), -l (list tests), test names (default: all).
# Failing images are pulled into tools/xtest/results/<date>/.
set -eu
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
DEV=/data/local/tmp/xtest

DRV=
case "${1:-}" in
   *.zip|*.so) DRV=$1; shift ;;
esac
if [ -z "$DRV" ]; then
   DRV=$(ls -t "$ROOT"/dist/radv-xclipse-*.zip 2>/dev/null | grep -v -e '-perfetto' -e glibc -e wayland | head -1)
   [ -n "$DRV" ] || { echo "error: no driver zip in dist/; build one or pass a path" >&2; exit 1; }
fi
[ -x out/xtest ] || { echo "error: build first: tools/xtest/build.sh <ndk>" >&2; exit 1; }
# Several adb connections (wireless + USB to the same phone): prefer wireless unless ANDROID_SERIAL
# is set.
if [ -z "${ANDROID_SERIAL:-}" ] && [ "$(adb devices | grep -c 'device$')" -gt 1 ]; then
   ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /:/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /_adb-tls-connect/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" {print $1; exit}')
   export ANDROID_SERIAL
fi
adb get-state >/dev/null 2>&1 || { echo "error: no device (adb devices)" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
case "$DRV" in
   *.zip) unzip -q -o "$DRV" vulkan.radeon.so -d "$TMP" ;;
   *) cp "$DRV" "$TMP/vulkan.radeon.so" ;;
esac
echo "driver: $DRV"

adb shell "rm -rf $DEV/out && mkdir -p $DEV" >/dev/null
adb push out/xtest "$TMP/vulkan.radeon.so" "$DEV/" >/dev/null
set +e
adb shell "cd $DEV && chmod 755 xtest && ./xtest -d ./vulkan.radeon.so -o $DEV/out $*"
status=$?
set -e
if adb shell "ls $DEV/out/*.ppm" >/dev/null 2>&1; then
   RES="results/$(date +%Y%m%d-%H%M%S)"
   mkdir -p "$RES"
   adb pull "$DEV/out/." "$RES/" >/dev/null
   echo "failure images: $(pwd)/$RES"
fi
exit $status
