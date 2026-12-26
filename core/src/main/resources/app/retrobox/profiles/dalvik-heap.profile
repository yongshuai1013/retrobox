# Dalvik／ART 堆大小的預設值（Android 2.0 起）。
# Google SDK 映像的 build.prop 沒寫（官方模擬器開機時才給），不給的話只有 16 MB，
# 4.x 的 system_server 會記憶體不足。default.prop 先載入、非 ro. 屬性後寫的為準，
# 所以韌體的 build.prop 有寫時仍以韌體為準。

[prop]
dalvik.vm.heapgrowthlimit = 64m
dalvik.vm.heapsize = 128m
