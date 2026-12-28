#!/bin/sh
# Build the iOS native-execution probe: an ELF32 ARMv7 PIE packaged
# as jniLibs/arm64-v8a/librbiosprobe.so.  The arm64 folder is the
# point -- Android only extracts the primary ABI's libs to
# nativeLibraryDir, and that is the one place an app may exec from.
# Whether the kernel compat layer then runs a 32-bit program is
# exactly what the probe measures on device.
set -eu
cd "$(dirname "$0")/../.."

CC=${ANDROID_NDK:-}/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
[ -x "$CC" ] || CC=${ANDROID_NDK:-$HOME/android-sdk/ndk}/*/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
[ -x "$CC" ] || CC=clang

OUT=app/src/main/jniLibs/arm64-v8a
mkdir -p "$OUT"
"$CC" --target=armv7a-linux-androideabi26 -marm -O2 -fPIE -pie \
    -Wall -Wextra -o "$OUT/librbiosprobe.so" native/iosprobe/probe.c
echo "built $OUT/librbiosprobe.so"
file "$OUT/librbiosprobe.so" || true
