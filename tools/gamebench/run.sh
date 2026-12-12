#!/bin/sh
# Run gamebench on the phone over adb against one or more drivers, alternating them each round
# (A B A B ...) so DVFS and heat hit every driver alike, then compare them (compare.py).
#
# usage: tools/gamebench/run.sh [-n rounds] [-t max_skin_C] [-c cpus] [-o label] driver... [-- gamebench args]
#   driver: a radv-xclipse zip or .so, or "vendor" for the phone's own driver (through the system
#           loader). Default: the newest plain dist/ zip. Pass -nobc to compare against vendor
#           (it has no BC formats, so RADV would otherwise sample BC7/BC1 and vendor RGBA8).
#           driver@VAR=value,VAR2=value runs that driver with those environment variables (driver
#           switches such as RADV_XCLIPSE_FILTER3D=0 or RADV_DEBUG=nodcc), as a driver of its own:
#           A/B a switch in the same interleaved rounds. The label is the driver's plus "@" and the
#           settings.
#   -n      rounds (default 3), -t wait before each run until the SKIN sensor is at most this
#           (default 37 C, below the first throttling step at 38; 0 = don't wait).
#   -c      CPUs to pin gamebench to (taskset -c): "auto" (default) = the core with the highest
#           cpu_capacity (the prime core, where a game's render thread runs), "none" = no pinning,
#           or a list such as 6-8. Unpinned, RADV's CPU times jump between two levels from frame to
#           frame as the thread moves between core types.
#   gamebench args: e.g. -r 960x540 -f 120 -s 0.5 deferred draws
# Results: tools/gamebench/results/<date>[-label]/ (one log per run, all.csv), comparison printed.
set -eu
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
DEV=/data/local/tmp/gamebench
ROUNDS=3 MAXT=37 LABEL= CPUS=auto
while [ $# -gt 0 ]; do
   case "$1" in
      -n) ROUNDS=$2; shift 2 ;;
      -t) MAXT=$2; shift 2 ;;
      -c) CPUS=$2; shift 2 ;;
      -o) LABEL=-$2; shift 2 ;;
      --) shift; break ;;
      *) DRIVERS="${DRIVERS:-} $1"; shift ;;
   esac
done
if [ -z "${DRIVERS:-}" ]; then
   DRIVERS=$(ls -t "$ROOT"/dist/radv-xclipse-*.zip 2>/dev/null | grep -v -e '-perfetto' -e glibc -e wayland | head -1)
   [ -n "$DRIVERS" ] || { echo "error: no driver given and no zip in dist/" >&2; exit 1; }
fi
[ -x out/gamebench ] || { echo "error: build first: tools/gamebench/build.sh <ndk>" >&2; exit 1; }
if [ -z "${ANDROID_SERIAL:-}" ] && [ "$(adb devices | grep -c 'device$')" -gt 1 ]; then
   ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /:/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" {print $1; exit}')
   export ANDROID_SERIAL
fi
adb get-state >/dev/null 2>&1 || { echo "error: no device (adb devices)" >&2; exit 1; }

if [ "$CPUS" = auto ]; then
   CPUS=$(adb shell 'for c in /sys/devices/system/cpu/cpu[0-9]*; do echo "$(cat $c/cpu_capacity 2>/dev/null || echo 0) ${c##*cpu}"; done' |
          tr -d '\r' | sort -n | tail -1 | cut -d' ' -f2)
fi
PIN=
if [ "$CPUS" != none ] && [ -n "$CPUS" ]; then
   # Android's toybox taskset takes a hex mask: 9 -> 200, 6-8 -> 1c0.
   MASK=$(echo "$CPUS" | awk -F, '{m = 0; for (i = 1; i <= NF; i++) {n = split($i, r, "-");
          lo = r[1]; hi = n > 1 ? r[2] : r[1]; for (c = lo; c <= hi; c++) m += 2 ^ c} printf "%x", m}')
   PIN="taskset $MASK"
fi
echo "pinned to CPU(s): ${CPUS:-none}"

RES="results/$(date +%Y%m%d-%H%M%S)$LABEL"
mkdir -p "$RES"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
adb shell "mkdir -p $DEV" >/dev/null
adb push out/gamebench "$DEV/" >/dev/null
adb shell "chmod 755 $DEV/gamebench"

# Labels and on-phone paths.
LABELS=
for spec in $DRIVERS; do
   d=${spec%%@*}
   envs=
   [ "$d" != "$spec" ] && envs=${spec#*@}
   case "$d" in
      vendor)
         # Through the system loader: the vendor driver's libraries are only in the sphal namespace.
         path=-L
         label=vendor ;;
      *.zip)
         label=$(basename "$d" .zip | sed 's/^radv-xclipse-//')
         mkdir -p "$TMP/$label"
         unzip -q -o "$d" vulkan.radeon.so -d "$TMP/$label"
         adb push "$TMP/$label/vulkan.radeon.so" "$DEV/$label.so" >/dev/null
         path="-d $DEV/$label.so" ;;
      *)
         label=$(basename "$d" .so)
         adb push "$d" "$DEV/$label.so" >/dev/null
         path="-d $DEV/$label.so" ;;
   esac
   if [ -n "$envs" ]; then
      label="$label@$envs"
      path="$(echo "$envs" | tr ',' ' ') $path"
   fi
   LABELS="$LABELS $label"
   printf '%s\t%s\n' "$label" "$path" >> "$TMP/paths"
done

# The live reading, from "Current temperatures from HAL": the "Cached temperatures" section
# above it can keep a value from long ago.
skin() {
   adb shell dumpsys thermalservice 2>/dev/null |
      awk -F'[=,]' '/^Current temperatures from HAL/ {hal = 1} hal && /mName=SKIN/ && /mValue/ {print $2; exit}'
}
wait_cool() {
   [ "$MAXT" = 0 ] && return
   i=0
   while :; do
      t=$(skin)
      [ -z "$t" ] && return
      awk "BEGIN {exit !($t <= $MAXT)}" && return
      [ $i -eq 0 ] && printf '  cooling (SKIN %s C > %s C)' "$t" "$MAXT"
      i=$((i + 1))
      [ $i -gt 60 ] && { echo " - gave up after 10 min"; return; }
      printf '.'
      sleep 10
   done
}

echo "round,driver,scenario,metric,median,p10,p90" > "$RES/all.csv"
r=1
while [ $r -le "$ROUNDS" ]; do
   for label in $LABELS; do
      path=$(awk -F'\t' -v l="$label" '$1 == l {print $2; exit}' "$TMP/paths")
      wait_cool
      echo "round $r: $label (SKIN $(skin) C)"
      log="$RES/$r-$label.txt"
      set +e
      # "VAR=v ... -d lib.so": the settings go before the command, as its environment.
      envpart=${path%%-[dL]*}
      adb shell "cd $DEV && $envpart $PIN ./gamebench ${path#"$envpart"} $*" > "$log" 2>&1
      st=$?
      set -e
      grep -v '^CSV' "$log" | grep -E 'FAIL|SKIP|SETUP' || true
      [ $st -ne 0 ] && echo "  exit status $st (see $log)"
      grep '^CSV,' "$log" | grep -v '^CSV,device,' | sed "s/^CSV,/$r,\"$label\",/" >> "$RES/all.csv"
   done
   r=$((r + 1))
done
echo "results: $(pwd)/$RES"
python3 -I compare.py "$RES/all.csv"
