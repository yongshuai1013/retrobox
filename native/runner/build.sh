#!/bin/sh
# Build the native-mode runner (librbself.so) into the app's jniLibs.
# Needs an NDK clang (or a host clang with an aarch64-linux-android
# target).  Guest frames run through it when a guest's native mode is
# on (Guest settings page); without the .so the toggle just errors.
set -eu
cd "$(dirname "$0")/../.."

CC=${ANDROID_NDK:-}/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
[ -x "$CC" ] || CC=${ANDROID_NDK:-$HOME/android-sdk/ndk}/*/toolchains/llvm/prebuilt/linux-x86_64/bin/clang
[ -x "$CC" ] || CC=clang

OUT=app/src/main/jniLibs/arm64-v8a
mkdir -p "$OUT"
"$CC" --target=aarch64-linux-android26 -O2 -fPIE -pie -Wall -fno-stack-protector \
    -o "$OUT/librbself.so" native/runner/rbself.c native/runner/rb_binder.c -ldl
echo "built $OUT/librbself.so"
