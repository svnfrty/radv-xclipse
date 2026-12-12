#!/bin/sh
# Copy the zips a build just wrote (newer than MARKER) to the phone's Download/radv folder, where
# the driver pickers in emulators and Bloodborne-Android can import them.
#
# usage: android/push-to-phone.sh MARKER
#   Called at the end of build.sh (the Android build) only. Skipped without a word when
#   PUSH=0, when adb is missing, or when no phone is connected. Several connections to the phone
#   (USB + wireless): wireless is used unless ANDROID_SERIAL says otherwise.
set -eu
cd "$(dirname "$0")/.."
MARKER=$1
DEST=/storage/emulated/0/Download/radv

[ "${PUSH:-1}" != 0 ] || exit 0
command -v adb >/dev/null 2>&1 || exit 0
if [ -z "${ANDROID_SERIAL:-}" ] && [ "$(adb devices | grep -c 'device$')" -gt 1 ]; then
   ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /:/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /_adb-tls-connect/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" {print $1; exit}')
   export ANDROID_SERIAL
fi
adb get-state >/dev/null 2>&1 || { echo "(no phone connected: not pushed)"; exit 0; }

ZIPS=$(find dist -maxdepth 1 -name '*.zip' -newer "$MARKER")
[ -n "$ZIPS" ] || exit 0
adb shell mkdir -p "$DEST"
for z in $ZIPS; do
   adb push "$z" "$DEST/" >/dev/null 2>&1
   # adb leaves a new file "pending" in MediaStore, which hides it from every app (file pickers,
   # emulators' driver import) until something rescans it.
   adb shell content call --uri content://media --method scan_file \
      --arg "/storage/emulated/0/Download/radv/$(basename "$z")" >/dev/null 2>&1 || true
   echo "pushed $z -> $DEST/"
done
