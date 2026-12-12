#!/bin/sh
# Record a Perfetto trace of a game running on radv-xclipse (Android, over adb).
#
# usage: tools/perf/capture.sh [-s seconds] [-p package] [-o out.pftrace] [-c] [-x]
#   -s  seconds to record (default 10)
#   -p  package of the game (default com.ducvd89.bloodborne)
#   -o  output file on the PC (default traces/<package>-<date>.pftrace)
#   -c  also record the game's own atrace slices (only if the app emits any)
#   -x  extra-verbose driver slices: none yet, reserved
#
# Needs the profiling driver build (PERFETTO=1 ./build.sh <ndk>) selected in the game, and
#   adb shell setprop debug.radv_xclipse_ptrace 1
# set BEFORE the game creates its Vulkan device (the script sets it and warns when the game is
# already running). Works on a retail phone: the driver's own slices, the scheduler, CPU and GPU
# frequency tracks and SurfaceFlinger's frame timeline are all open to the adb shell user.
# View the result with tools/perf/frameflame.py (per-frame flamegraphs) or in ui.perfetto.dev.
set -eu

SECS=10
PKG=com.ducvd89.bloodborne
OUT=
ATRACE_APP=0
while getopts "s:p:o:cx" opt; do
   case $opt in
      s) SECS=$OPTARG ;;
      p) PKG=$OPTARG ;;
      o) OUT=$OPTARG ;;
      c) ATRACE_APP=1 ;;
      x) ;;
      *) sed -n '2,10p' "$0"; exit 1 ;;
   esac
done

command -v adb >/dev/null || { echo "error: adb not found" >&2; exit 1; }
# Several adb connections (wireless + USB to the same phone): prefer wireless unless ANDROID_SERIAL
# is set.
if [ -z "${ANDROID_SERIAL:-}" ] && [ "$(adb devices | grep -c 'device$')" -gt 1 ]; then
   ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /:/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" && $1 ~ /_adb-tls-connect/ {print $1; exit}')
   [ -n "$ANDROID_SERIAL" ] || ANDROID_SERIAL=$(adb devices | awk '$2 == "device" {print $1; exit}')
   export ANDROID_SERIAL
fi
adb get-state >/dev/null 2>&1 || { echo "error: no device (adb devices)" >&2; exit 1; }

HERE=$(cd "$(dirname "$0")" && pwd)
[ -n "$OUT" ] || OUT="$HERE/traces/$(echo "$PKG" | tr . _)-$(date +%Y%m%d-%H%M%S).pftrace"
case "$OUT" in /*) ;; *) OUT="$(pwd)/$OUT" ;; esac
mkdir -p "$(dirname "$OUT")"

# The layer is chosen at vkCreateDevice: a game started before the prop was set has no slices.
if [ "$(adb shell getprop debug.radv_xclipse_ptrace | tr -d '\r')" != 1 ]; then
   adb shell setprop debug.radv_xclipse_ptrace 1
   if adb shell pidof "$PKG" >/dev/null 2>&1; then
      echo "warning: $PKG was already running before debug.radv_xclipse_ptrace was set;" >&2
      echo "         restart it (and reach the scene again) for driver slices" >&2
   fi
fi

APP_ATRACE=
if [ "$ATRACE_APP" = 1 ]; then
   APP_ATRACE="atrace_apps: \"$PKG\""
fi

DEV=/data/misc/perfetto-traces/radv-xclipse.pftrace
echo "recording ${SECS}s of $PKG ..."
adb shell perfetto --txt -c - -o "$DEV" <<EOF 2>&1 | grep -v -e 'No PTY' -e '^$' -e perfetto_cmd >&2 || true
buffers { size_kb: 262144 fill_policy: RING_BUFFER }
buffers { size_kb: 8192 fill_policy: RING_BUFFER }
duration_ms: $((SECS * 1000))
flush_period_ms: 1000

data_sources {
  config {
    name: "track_event"
    target_buffer: 0
    track_event_config {
      enabled_categories: "mesa.default"
      disabled_categories: "*"
    }
  }
}

data_sources {
  config {
    name: "linux.ftrace"
    target_buffer: 0
    ftrace_config {
      ftrace_events: "sched/sched_switch"
      ftrace_events: "sched/sched_waking"
      ftrace_events: "power/cpu_frequency"
      ftrace_events: "power/cpu_idle"
      ftrace_events: "power/gpu_frequency"
      compact_sched { enabled: true }
      atrace_categories: "gfx"
      atrace_categories: "view"
      $APP_ATRACE
    }
  }
}

data_sources {
  config {
    name: "linux.process_stats"
    target_buffer: 1
    process_stats_config { scan_all_processes_on_start: true }
  }
}

data_sources {
  config {
    name: "android.surfaceflinger.frametimeline"
    target_buffer: 1
  }
}
EOF

adb pull "$DEV" "$OUT" >/dev/null
adb shell rm -f "$DEV"
echo "trace: $OUT ($(du -h "$OUT" | cut -f1))"
echo "view:  $HERE/frameflame.py $OUT   (or open it in https://ui.perfetto.dev)"
