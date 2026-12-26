# /system/bin/sdcard 的替身（6.0 起）
#
# vold 掛好外接或模擬儲存後，會 fork `/system/bin/sdcard`（FUSE 守護行程），然後**等**：
#
#     dev_t before = GetDevice("/mnt/runtime/write/<名字>");
#     ...
#     while (before == GetDevice(...)) sleep(50ms);
#
# 也就是一直 stat 那個掛載點，等 FUSE 把它蓋掉、st_dev 改變才往下走。引擎沒有 FUSE
# （需要核心的 /dev/fuse 與真正的 mount），等不到就永遠停在
# 「Waiting for FUSE to spin up…」，MountService 不就緒、開機永遠在動畫。
#
# 這個替身做兩件事：
#   1. 把三個掛載點換成指向 /proc 的符號連結——st_dev 就變了，vold 的等待結束；
#   2. 長眠（vold 卸載時會 kill 它並 waitpid）。
#
# 檔案的存取不走這條路：引擎的 util/path.c 會把 /storage/emulated/0、/storage/sdcard
# 這些路徑直接接到客體的共同資料夾，所以「掛載」是不是真的不影響 App 讀寫 SD 卡。
[files]
system/bin/sdcard <<END
#!/system/bin/sh
# vold 的 FUSE 替身：讓 /mnt/runtime/* 的 st_dev 改變，然後長眠。
log=/data/sdcard-stub.log
echo "argv: $*" >> $log
name=
for a in "$@"; do
    name=$a
done
if [ -z "$name" ]; then
    name=emulated
fi
for d in default read write; do
    p=/mnt/runtime/$d/$name
    rm -rf "$p" 2>/dev/null
    ln -s /proc "$p" 2>/dev/null || echo "ln $p failed" >> $log
done
echo "ready: $name" >> $log
while :; do
    sleep 3600
done
END
