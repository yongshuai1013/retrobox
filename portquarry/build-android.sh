#!/usr/bin/env bash
# Builds the vendored PortQuarry iOS 6 engine (Rust) and OpenAL Soft into the
# RetroBox APK's jniLibs/assets. Upstream: atomsprout/portquarry (Apache-2.0),
# vendored at commit 3835aa3; see README-RETROBOX.md in this directory.
set -euo pipefail
cd "$(dirname "$0")/.."
sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:?Set ANDROID_SDK_ROOT}}
ndk=${ANDROID_NDK:-$sdk/ndk/27.2.12479018}
host=linux-x86_64
linker="$ndk/toolchains/llvm/prebuilt/$host/bin/aarch64-linux-android24-clang"
test -x "$linker"
libs=app/src/main/jniLibs/arm64-v8a
mkdir -p "$libs" app/src/main/assets build/portquarry

# No --locked: the fstool dependency was added without a local cargo to
# regenerate Cargo.lock, so CI resolves it. Re-lock once a cargo is handy.
CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="$linker" CC_aarch64_linux_android="$linker" \
    AR_aarch64_linux_android="${linker%/*}/llvm-ar" \
    cargo build --release --lib --target aarch64-linux-android \
        --manifest-path portquarry/mobile/Cargo.toml --features android-jit
cp portquarry/mobile/target/aarch64-linux-android/release/libportquarry_mobile.so "$libs/"

# OpenAL Soft (audio): upstream script stages into <output>/package/{lib,assets}.
stage=build/portquarry/openal-stage
rm -rf "$stage"
mkdir -p "$stage/package/lib/arm64-v8a" "$stage/package/assets"
bash portquarry/android/build-openal.sh "$ndk" build/portquarry "$stage"
cp "$stage/package/lib/arm64-v8a/libopenal.so" "$libs/"
cp "$stage/package/assets/"*.tar.bz2 "$stage/package/assets/OPENAL-SOFT-NOTICES.txt" app/src/main/assets/

"${linker%/*}/llvm-strip" --strip-unneeded "$libs/libportquarry_mobile.so" "$libs/libopenal.so"
ls -lh "$libs/libportquarry_mobile.so" "$libs/libopenal.so"
