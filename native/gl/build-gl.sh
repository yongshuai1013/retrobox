#!/bin/bash
# 建置 GPU 加速元件：
#   客體（32 位元 ARM，放進客體 system/）：app/src/main/assets/rbgl/*.so
#   主機渲染器（arm64，bionic，使用手機的 EGL/GLES）：app/src/main/jniLibs/arm64-v8a/librbgl.so
#
# 用法：native/gl/build-gl.sh
# 環境變數：ANDROID_NDK（必要，r27c 測試過）、WORK（預設 /var/tmp/rb-build/gl）、
#           HOSTCXX（編 emugen 用的本機 C++ 編譯器，預設 c++）。
# 授權：AOSP 模擬器 GPU 模擬程式碼（native/gl/aosp/）為 Apache 2.0。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PROJ="$(dirname "$(dirname "$HERE")")"
WORK="${WORK:-/var/tmp/rb-build/gl}"
: "${ANDROID_NDK:?請設定 ANDROID_NDK}"
BIN="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
GEN="$WORK/gen"
mkdir -p "$WORK" "$GEN"

echo "== 1/3 emugen 與解碼器／編碼器"
"${HOSTCXX:-c++}" -O1 -w -include unistd.h -o "$WORK/emugen" "$HERE"/aosp/emugen/*.cpp
spec="$HERE/aosp/spec"
for n in gl gl2 renderControl; do
    mkdir -p "$GEN/enc_$n" "$GEN/dec_$n"
    "$WORK/emugen" -E "$GEN/enc_$n" -i "$spec" "$n"
    "$WORK/emugen" -D "$GEN/dec_$n" -i "$spec" "$n"
done
python3 "$HERE/fix64.py" "$GEN"/dec_*/*.cpp

echo "== 2/3 客體函式庫（armv7a，android-21）"
CXX="$BIN/armv7a-linux-androideabi21-clang++"
CC="$BIN/armv7a-linux-androideabi21-clang"
O="$WORK/guest-obj"
OUT="${GUEST_OUT:-$PROJ/app/src/main/assets/rbgl}"
rm -rf "$O"; mkdir -p "$O" "$OUT"
# -fmax-type-align=1：編碼器直接用型別指標寫入封包（位移可能是奇數），不讓編譯器合併成
# STRD／STM（ARM 上需要對齊，否則 SIGBUS）。
FLAGS="-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -include unistd.h -include cutils/log.h -O2 -fPIC -fno-exceptions -fno-rtti -fno-threadsafe-statics
    -fmax-type-align=1 -fno-unwind-tables -fno-asynchronous-unwind-tables -DANDROID -I$HERE/compat -I$HERE/include -I$HERE/aosp
    -I$HERE/aosp/guest -I$spec -I$GEN/enc_gl -I$GEN/enc_gl2 -I$GEN/enc_renderControl -w"
LD="-shared -nostdlib++ -Wl,--hash-style=sysv -Wl,--no-undefined -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=4096"
# 連結用的 libcutils 替身（執行時用客體韌體自己的）。
$CC -shared -fPIC -O2 -Wl,-soname,libcutils.so -o "$O/libcutils.so" "$HERE/guest/stub_cutils.c"
cxx() { $CXX $FLAGS "${@:3}" -c "$1" -o "$2"; }
cxx "$HERE/guest/rb_cxx.cpp" "$O/rb_cxx.o"
A="$HERE/aosp/guest"
group() { # 名稱 依賴... -- 來源...
    local name=$1; shift; local deps=""
    while [ "$1" != "--" ]; do deps="$deps $1"; shift; done; shift
    local objs=""
    for f in "$@"; do
        cxx "$f" "$O/$name-$(basename "$f" .cpp).o" -DLOG_TAG=\"rbgl\"
        objs="$objs $O/$name-$(basename "$f" .cpp).o"
    done
    $CXX $LD -Wl,-soname,"lib$name.so" -o "$OUT/lib$name.so" $objs "$O/rb_cxx.o" $deps "$O/libcutils.so" -llog -ldl
}
# 和 AOSP 一樣：兩個 GLES 編碼器的符號重名，各自成一個函式庫。
common="$A/GLClientState.cpp $A/GLSharedGroup.cpp $A/glUtils.cpp"
group rbgl_rc -- "$GEN/enc_renderControl/renderControl_enc.cpp" "$GEN/enc_renderControl/renderControl_client_context.cpp" "$A/glUtils.cpp"
group rbgl_enc1 -- "$GEN/enc_gl/gl_enc.cpp" "$GEN/enc_gl/gl_client_context.cpp" "$GEN/enc_gl/gl_entry.cpp" \
    "$A/GLEncoder.cpp" "$A/GLEncoderUtils.cpp" $common
group rbgl_enc2 -- "$GEN/enc_gl2/gl2_enc.cpp" "$GEN/enc_gl2/gl2_client_context.cpp" "$GEN/enc_gl2/gl2_entry.cpp" \
    "$A/GL2Encoder.cpp" "$A/GL2EncoderUtils.cpp" $common
group rbglcommon "$OUT/librbgl_rc.so" "$OUT/librbgl_enc1.so" "$OUT/librbgl_enc2.so" -- \
    "$A/HostConnection.cpp" "$A/QemuPipeStream.cpp" "$A/ThreadInfo.cpp"
emul() { # 輸出 旗標 來源...
    local out=$1 extra=$2; shift 2
    local objs=""
    for f in "$@"; do
        cxx "$f" "$O/$(basename "$out" .so)-$(basename "$f" .cpp).o" $extra
        objs="$objs $O/$(basename "$out" .so)-$(basename "$f" .cpp).o"
    done
    $CXX $LD -Wl,-soname,"$(basename "$out")" -o "$out" $objs "$O/rb_cxx.o" "$OUT/librbglcommon.so" \
        "$OUT/librbgl_rc.so" "$OUT/librbgl_enc1.so" "$OUT/librbgl_enc2.so" "$O/libcutils.so" -llog -ldl
}
emul "$OUT/libEGL_emulation.so" "-DLOG_TAG=\"EGL_emulation\" -DEGL_EGLEXT_PROTOTYPES -DWITH_GLES2" \
    "$A/eglDisplay.cpp" "$A/egl.cpp" "$A/ClientAPIExts.cpp"
emul "$OUT/libGLESv1_CM_emulation.so" "-DLOG_TAG=\"GLES_emulation\" -DGL_GLEXT_PROTOTYPES" "$A/gl.cpp"
emul "$OUT/libGLESv2_emulation.so" "-DLOG_TAG=\"GLESv2_emulation\" -DGL_GLEXT_PROTOTYPES" "$A/gl2.cpp"
emul "$OUT/gralloc.retrobox.so" "-DLOG_TAG=\"gralloc_rbgl\"" "$A/gralloc.cpp"
# 軟體 keymaster（4.2–4.4 的 keystore 用，見 native/keystore/）：
# 密碼運算用客體韌體自己的 libcrypto.so，連結時對 stub 連、
# 未解析符號執行時由客體的 libcrypto 解析。
echo 'void rb_crypto_stub(void) {}' | $CC -shared -fPIC -x c - \
    -Wl,-soname,libcrypto.so -o "$O/libcrypto.so"
$CC -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -O2 -fPIC -shared -Wall \
    -Wl,--hash-style=sysv -Wl,--allow-shlib-undefined \
    -Wl,-z,max-page-size=4096 -Wl,-soname,keystore.retrobox.so \
    -o "$OUT/keystore.retrobox.so" \
    "$PROJ/native/keystore/keystore_retrobox.c" "$O/libcrypto.so"
# 假 sensors HAL（HTC 1.6 用，見 native/sensors/）：原廠
# sensors.bahamas.so 被 keep-hal 清掉後 SensorService 載不到模組，
# system_server signal 11 重拉。只用舊 bionic 符號。
$CC -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -O2 -fPIC -shared -Wall \
    -Wl,--hash-style=sysv -Wl,--no-undefined \
    -Wl,-z,max-page-size=4096 -Wl,-soname,sensors.retrobox.so \
    -o "$OUT/sensors.retrobox.so" \
    "$PROJ/native/sensors/sensors_retrobox.c"
# Symbol gate: guest libs are built against android-21 headers but run
# on 2.3/4.4.  signal/sigemptyset & friends are only exported from
# API 21 (header-inline before), and fortify __*_chk from API 17;
# referencing either is a dlopen failure on old guests (Build #20
# wallpaper crash handler broke 2.3+4.4 SF exactly this way).
for f in "$OUT"/*.so; do
    if "$BIN/llvm-nm" -D --undefined-only "$f" | grep -Ew 'signal|sigemptyset|sigfillset|sigaddset|sigdelset|sigismember|__libc_current_sigrtmin|__libc_current_sigrtmax|__[A-Za-z0-9_]+_chk'; then
        echo "old-bionic-missing symbol in $f"; exit 1
    fi
done
for f in "$OUT"/*.so; do "$BIN/llvm-strip" --strip-unneeded "$f"; done

echo "== 3/3 主機渲染器（arm64）"
HOST_OUT="${HOST_OUT:-$PROJ/app/src/main/jniLibs/arm64-v8a}"
mkdir -p "$HOST_OUT"
"$BIN/aarch64-linux-android25-clang++" -O2 -std=c++17 -fPIE -pie -static-libstdc++ -w \
    -I"$HERE/host/compat" -I"$HERE/aosp" -I"$HERE/aosp/dec" -I"$HERE/aosp/guest" -I"$spec" \
    -I"$GEN/dec_gl" -I"$GEN/dec_gl2" -I"$GEN/dec_renderControl" \
    "$HERE/host/rbgl.cpp" "$HERE/host/compat/osDynLibrary.cpp" "$HERE/aosp/dec/GLDecoder.cpp" \
    "$HERE/aosp/dec/GL2Decoder.cpp" "$GEN"/dec_*/*_dec.cpp "$GEN"/dec_*/*_server_context.cpp \
    -ldl -llog -o "$HOST_OUT/librbgl.so"
"$BIN/llvm-strip" "$HOST_OUT/librbgl.so"
# GPU 直接呈現橋（app 行程 JNI，API 29+ HardwareBuffer handle 傳送）
"$BIN/aarch64-linux-android29-clang++" -O2 -std=c++17 -fPIC -shared -w \
    "$HERE/host/rbpresent.cpp" -landroid -o "$HOST_OUT/librbpresent.so"
"$BIN/llvm-strip" "$HOST_OUT/librbpresent.so"
ls -l "$OUT" "$HOST_OUT/librbgl.so"
