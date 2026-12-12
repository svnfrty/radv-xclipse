#!/bin/sh
# Cross-build dEQP-VK (Khronos Vulkan CTS) as a native Android arm64 executable, plus the loader
# shim libvkshim.so, into tools/cts/out/.
#
# usage: tools/cts/build-cts.sh <android-ndk> [VK-GL-CTS checkout]
#   checkout default: ~/Projects/ext/VK-GL-CTS (vulkan-cts-1.4.7.1 with external/fetch_sources.py
#   already run). Build dir: <checkout>/build-android-exe. JOBS overrides the job count.
set -eu
cd "$(dirname "$0")"
HERE=$(pwd)
ROOT=$(cd ../.. && pwd)
NDK=${1:?usage: build-cts.sh <android-ndk> [cts checkout]}
CTS=${2:-$HOME/Projects/ext/VK-GL-CTS}
B="$CTS/build-android-exe"
mkdir -p out

CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang"
$CC -shared -fPIC -O2 -fvisibility=hidden -I"$ROOT/include" -o out/libvkshim.so vkshim.c -ldl
echo "built $HERE/out/libvkshim.so"

if [ ! -f "$B/build.ninja" ]; then
   cmake -S "$CTS" -B "$B" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DDEQP_TARGET=android -DDEQP_TARGET_TOOLCHAIN=ndk-modern \
      -DDEQP_ANDROID_EXE=ON \
      -DANDROID_NDK_PATH="$NDK" -DANDROID_ABI=arm64-v8a -DDE_ANDROID_API=34
   # (No CMAKE_TOOLCHAIN_FILE: CTS includes targets/android/ndk-modern.cmake itself.)
fi
ninja -C "$B" -j "${JOBS:-$(nproc)}" deqp-vk
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" -o out/deqp-vk "$B/external/vulkancts/modules/vulkan/deqp-vk"
echo "built $HERE/out/deqp-vk"
