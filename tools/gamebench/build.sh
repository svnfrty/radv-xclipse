#!/bin/sh
# Build gamebench for Android arm64, or for this PC with HOST=1 (against the system loader, -L).
# usage: tools/gamebench/build.sh [path-to-android-ndk]     -> tools/gamebench/out/gamebench
set -eu
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
mkdir -p out
# SPIR-V for every shader, as C arrays in out/shaders.h (spv_<file>_<ext>).
: > out/shaders.h
for f in shaders/*; do
   b=$(basename "$f"); var=spv_$(echo "$b" | tr '.' '_')
   glslangValidator -V --target-env vulkan1.3 --vn "$var" -o "out/$b.h" "$f" >/dev/null 2>&1 ||
      glslangValidator -V --target-env vulkan1.3 --vn "$var" -o "out/$b.h" "$f"
   echo "#include \"$b.h\"" >> out/shaders.h
done
CFLAGS="-std=gnu11 -O2 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -I$ROOT/include -Iout"
if [ "${HOST:-0}" = 1 ]; then
   cc $CFLAGS -o out/gamebench-host gamebench.c -ldl -lm
   echo "built $(pwd)/out/gamebench-host"
   exit 0
fi
NDK="${1:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
[ -n "$NDK" ] && [ -d "$NDK" ] || { echo "error: pass the Android NDK path" >&2; exit 1; }
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang"
$CC $CFLAGS -o out/gamebench gamebench.c -ldl -lm
echo "built $(pwd)/out/gamebench"
