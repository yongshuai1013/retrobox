#!/bin/bash
# 交叉編譯 RetroBox 的原生部分（Android arm64 主機用）：
#   libqemu.so    ── QEMU 8.2.4 arm-linux-user + SENSES 修補 + engine/rb/（靜態 musl，32 位元客體）
#   libqemu64.so  ── 同上，aarch64-linux-user（64 位元客體，Android 8.0+）
#   libbinderd.so ── 本專案的 binder 服務程式（靜態 musl）
#
# 不需要 root：以 unshare 建立的使用者命名空間跑 Alpine chroot。
# 需要：x86_64 Linux（核心允許非特權 user namespace）、curl、patch、網路。
#
# 用法：engine/build-native.sh            # 產物放到 app/src/main/jniLibs/arm64-v8a/
# 環境變數：WORK（工作目錄，預設 /var/tmp/rb-build）、LTO=0 關閉 LTO、
#          ARCHS（預設 aarch64；可設 "x86_64" 產生桌面測試版到 $WORK/out-x86_64/）、
#          GUESTS（客體架構，預設 "arm aarch64"；可只要一個如 GUESTS=aarch64）。
#
# 授權：QEMU 與 engine/senses/ 為 GPLv2；散布產物時必須一併提供本目錄的
# 原始碼（修補、原始檔與本腳本即為「完整對應原始碼」的建置部分）。
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PROJ="$(dirname "$HERE")"
WORK="${WORK:-/var/tmp/rb-build}"
LTO="${LTO:-1}"
OUT="${OUT:-$PROJ/app/src/main/jniLibs/arm64-v8a}"
ARCHS="${ARCHS:-aarch64}"
GUESTS="${GUESTS:-arm aarch64}"

QEMU_VER=8.2.4
QEMU_SHA256=ecf5537feab92641b99d7482f551f2195d3a5bd34acef9d52bfbff353a607397
ALP_FILE=alpine-minirootfs-3.20.10-x86_64.tar.gz
ALP_SHA256=0d44a414245f043ae56872a23762e6c9bee585da2cbe4aa81cbd0331eaf53223
ALP_URL=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/$ALP_FILE

ALP="$WORK/alp"
mkdir -p "$WORK" "$OUT"

fetch() { # url file sha256
    [ -f "$2" ] || curl -fsSL "$1" -o "$2"
    echo "$3  $2" | sha256sum -c --quiet - || { echo "檢查碼不符：$2"; rm -f "$2"; exit 1; }
}

if [ ! -x "$ALP/bin/busybox" ]; then
    fetch "$ALP_URL" "$WORK/$ALP_FILE" "$ALP_SHA256"
    mkdir -p "$ALP"
    tar -xzf "$WORK/$ALP_FILE" -C "$ALP" --no-same-owner
fi
cp -f /etc/resolv.conf "$ALP/etc/resolv.conf"

# 在 chroot 裡執行；/src = 專案（唯讀用途），/work = 工作目錄。
in_alp() {
    ALP="$ALP" PROJ="$PROJ" WORK="$WORK" unshare -r -m sh -c '
        mount --rbind /proc "$ALP/proc" && mount --rbind /dev "$ALP/dev"
        mkdir -p "$ALP/src" "$ALP/work"
        mount --rbind "$PROJ" "$ALP/src" && mount --rbind "$WORK" "$ALP/work"
        exec /usr/sbin/chroot "$ALP" /usr/bin/env -i \
            PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TERM=dumb LTO="$2" QEMU_VER="$3" \
            /bin/sh -euc "$1"
    ' sh "$1" "$LTO" "$QEMU_VER"
}

echo "== 1/4 建置工具"
in_alp '
apk add -q --no-progress build-base meson samurai pkgconf python3 py3-distlib bison flex \
    linux-headers glib-dev clang lld llvm patch 2>&1 | grep -v "Failed to set ownership" || true
'

for ARCH in $ARCHS; do
case "$ARCH" in
aarch64)
in_alp '
if [ ! -f /work/a64/usr/lib/libglib-2.0.a ]; then
    mkdir -p /work/a64/etc/apk
    apk --arch aarch64 --root /work/a64 --initdb --keys-dir /usr/share/apk/keys/aarch64 \
        --repositories-file /etc/apk/repositories --no-progress add --no-scripts --no-cache \
        musl-dev gcc g++ glib-dev glib-static zlib-dev zlib-static linux-headers \
        gettext-static pcre2-dev libffi-dev libintl 2>&1 | grep -v "Failed to set ownership" || true
fi
mkdir -p /work/cross
T="--target=aarch64-alpine-linux-musl --sysroot=/work/a64"
printf "#!/bin/sh\nexec clang %s --start-no-unused-arguments -fuse-ld=lld --end-no-unused-arguments \"\$@\"\n"   "$T" > /work/cross/a64-gcc
printf "#!/bin/sh\nexec clang++ %s --start-no-unused-arguments -fuse-ld=lld --end-no-unused-arguments \"\$@\"\n" "$T" > /work/cross/a64-g++
for t in ar nm ranlib objcopy strip strings; do
    printf "#!/bin/sh\nexec llvm-%s \"\$@\"\n" "$t" > /work/cross/a64-$t
done
printf "#!/bin/sh\nexec ld.lld \"\$@\"\n" > /work/cross/a64-ld
printf "#!/bin/sh\nPKG_CONFIG_LIBDIR=/work/a64/usr/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=/work/a64 exec pkgconf \"\$@\"\n" > /work/cross/a64-pkg-config
chmod +x /work/cross/*
'
;;
x86_64)
in_alp '
apk add -q --no-progress glib-static zlib-dev zlib-static gettext-static pcre2-dev libffi-dev \
    2>&1 | grep -v "Failed to set ownership" || true
'
;;
*) echo "不支援的架構：$ARCH"; exit 1 ;;
esac
done

echo "== 2/4 QEMU 原始碼與修補"
fetch "https://download.qemu.org/qemu-$QEMU_VER.tar.xz" "$WORK/qemu-$QEMU_VER.tar.xz" "$QEMU_SHA256"
STAMP=$(cat "$HERE"/senses/patches/*.patch "$HERE"/senses/src/* "$HERE"/rb/*.[ch] "$HERE"/rb/patches/*.patch | sha256sum | cut -d' ' -f1)
QDIR="$WORK/qemu-src"
if [ "$(cat "$QDIR/.rb-stamp" 2>/dev/null)" != "$STAMP" ]; then
    rm -rf "$QDIR" && mkdir -p "$QDIR"
    tar -xf "$WORK/qemu-$QEMU_VER.tar.xz" -C "$QDIR" --strip-components=1
    # 先把 SENSES 與 RetroBox 自己的原始檔放進樹裡,修補才套得上去:
    # 0102/0103 改的就是這些 guest_*.c 檔本身。0102 與 0103 的內容已併入
    # senses/src(0103 併入後又改過,再套一次會重複定義函式),所以跳過它們。
    cp -f "$HERE"/senses/src/* "$QDIR/linux-user/"
    cp -f "$HERE"/rb/*.[ch] "$QDIR/linux-user/"
    # 先套 SENSES 修補，再套 RetroBox 自己的（engine/rb/patches/）。
    for p in "$HERE"/senses/patches/*.patch "$HERE"/rb/patches/*.patch; do
        case "$p" in
        */0102-guest-mmap-rnd-bits.patch|*/0103-ashmem-fstat-char-device.patch)
            echo "跳過 $p(內容已在 senses/src 裡,見上方註解)"; continue ;;
        esac
        patch --batch -d "$QDIR" -p1 -N -s < "$p" || { echo "修補失敗：$p"; exit 1; }
    done
    # GPLv2 §2a：被修改的檔案要有醒目的修改聲明。
    cat "$HERE"/senses/patches/*.patch "$HERE"/rb/patches/*.patch | sed -n 's|^--- a/||p' | awk '{print $1}' | sort -u |
    while read -r f; do
        [ -f "$QDIR/$f" ] || continue
        case "$f" in
            *.build|*.mak|Makefile*) pre='# '; o=''; c='' ;;
            *) pre=' * '; o='/*'; c=' */' ;;
        esac
        { [ -n "$o" ] && echo "$o"
          echo "${pre}MODIFIED for RetroBox using the ISTRATII_TECH SENSES patch set"
          echo "${pre}and RetroBox's own changes (Android ARM32/ARM64 guest under user-mode"
          echo "${pre}translation), 2026. See engine/senses/NOTICE and engine/rb/."
          [ -n "$c" ] && echo "$c"
          cat "$QDIR/$f"; } > "$QDIR/$f.notice" && mv "$QDIR/$f.notice" "$QDIR/$f"
    done
    # RetroBox 補充檔的 meson.build 註冊(檔案本身已在套修補前複製進去)。
    for f in "$HERE"/rb/*.c; do
        sed -i "/^specific_ss.add_all(when: 'CONFIG_LINUX_USER'/i linux_user_ss.add(files('$(basename "$f")'))" \
            "$QDIR/linux-user/meson.build"
    done
    grep -q "rb_memfd.c" "$QDIR/linux-user/meson.build"
    echo "$STAMP" > "$QDIR/.rb-stamp"
fi

# 一個架構一份建置目錄與產物。
for ARCH in $ARCHS; do
case "$ARCH" in
aarch64) CROSS="--cross-prefix=/work/cross/a64-"; CC=/work/cross/a64-gcc; CXX=/work/cross/a64-g++; STRIP=llvm-strip ;;
x86_64) CROSS=""; CC=clang; CXX=clang++; STRIP=llvm-strip ;;
esac

# 客體目標清單:同一個 QEMU 原始碼樹、同一份 configure,兩個目標一起編
# (修補以 TARGET_AARCH64 等巨集在編譯期區分 32/64 位元客體,見各 guest_*.c)。
TARGET_LIST=""
NINJA_TARGETS=""
STRIP_CMDS=""
for G in $GUESTS; do
case "$G" in
arm) TARGET_LIST="${TARGET_LIST}arm-linux-user,"; NINJA_TARGETS="$NINJA_TARGETS qemu-arm"
     STRIP_CMDS="${STRIP_CMDS}$STRIP -o /work/out-$ARCH/qemu-arm qemu-arm
" ;;
aarch64) TARGET_LIST="${TARGET_LIST}aarch64-linux-user,"; NINJA_TARGETS="$NINJA_TARGETS qemu-aarch64"
     STRIP_CMDS="${STRIP_CMDS}$STRIP -o /work/out-$ARCH/qemu-aarch64 qemu-aarch64
" ;;
*) echo "不支援的客體架構：$G（可用 arm / aarch64）"; exit 1 ;;
esac
done
TARGET_LIST="${TARGET_LIST%,}"

echo "== 3/4 編譯 qemu（客體：$TARGET_LIST，主機：$ARCH）"
in_alp "
mkdir -p /work/qemu-build-$ARCH && cd /work/qemu-build-$ARCH
CFG=\"$CROSS --static --target-list=$TARGET_LIST --disable-system
  --disable-tools --disable-docs --disable-guest-agent --disable-werror
  --without-default-features --extra-cflags=-O3 --extra-ldflags=-Wl,-z,max-page-size=16384\"
[ \"\$LTO\" = 1 ] && CFG=\"\$CFG --enable-lto\"
KEY=\$(echo \$CFG \$(cat /work/qemu-src/.rb-stamp) | sha256sum | cut -d' ' -f1)
if [ \"\$(cat .rb-cfg 2>/dev/null)\" != \"\$KEY\" ]; then
    rm -rf ./*
    /work/qemu-src/configure \$CFG > ../configure-$ARCH.log 2>&1 || { tail -40 ../configure-$ARCH.log; exit 1; }
    echo \"\$KEY\" > .rb-cfg
fi
ninja$NINJA_TARGETS
mkdir -p /work/out-$ARCH
$STRIP_CMDS
"

echo "== 4/4 編譯 binderd、radiod（$ARCH）"
in_alp "
$CXX -static -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
    -I/src/engine/senses/src /src/native/binderd/binderd.cpp -o /work/out-$ARCH/binderd
# radiod：lwIP 是 C，先編成目的檔再連結。
rm -rf /work/out-$ARCH/lwip && mkdir -p /work/out-$ARCH/lwip && cd /work/out-$ARCH/lwip
for f in /src/native/radiod/lwip/src/core/*.c /src/native/radiod/lwip/src/core/ipv[46]/*.c; do
    $CC -c -O2 -I/src/native/radiod/lwip/src/include -I/src/native/radiod/lwip/port \$f
done
$CXX -static -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
    -I/src/native/radiod -I/src/native/radiod/lwip/src/include -I/src/native/radiod/lwip/port \
    /src/native/radiod/*.cpp /src/native/radiod/*/*.cpp ./*.o -o /work/out-$ARCH/radiod
$STRIP /work/out-$ARCH/binderd /work/out-$ARCH/radiod
"

if [ "$ARCH" = aarch64 ]; then
    for G in $GUESTS; do
    case "$G" in
    arm) cp -f "$WORK/out-aarch64/qemu-arm" "$OUT/libqemu.so" ;;
    aarch64) cp -f "$WORK/out-aarch64/qemu-aarch64" "$OUT/libqemu64.so" ;;
    esac
    done
    cp -f "$WORK/out-aarch64/binderd" "$OUT/libbinderd.so"
    cp -f "$WORK/out-aarch64/radiod" "$OUT/libradiod.so"
    chmod 755 "$OUT"/*.so
    ls -l "$OUT"
    sha256sum "$OUT"/*.so
else
    ls -l "$WORK/out-$ARCH"
fi
done
