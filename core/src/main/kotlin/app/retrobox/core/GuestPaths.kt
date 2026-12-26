package app.retrobox.core

import java.io.File

/** 一套客體系統在主機上的檔案配置。路徑要短：Unix socket 路徑上限 108 位元組。 */
class GuestPaths(val root: File) {
    /** 客體根目錄（qemu -L）。 */
    val tree = File(root, "tree")

    /** recovery ramdisk 解出的樹（恢復模式的客體根目錄，qemu -L）。 */
    val recovery = File(root, "recovery")

    /** 用戶上載／匯入保留的 recovery 映像本體（恢復模式來源，存客體目錄）。 */
    val recoveryImage = File(root, "recovery.img")

    /** 每次開機重建的執行期檔案（socket、紀錄）。 */
    val run = File(root, "run")

    /** 客體的 /sdcard。匯入新韌體時保留。 */
    val sdcard = File(root, "sdcard")

    /** 客體檔案擁有者對照表（chown 模擬），跨重開機保存。 */
    val owners = File(root, "owners")

    val info = File(root, "firmware.properties")

    /** 匯入時保留的原廠 kernel 段（供分區備份組出完整 boot.img；SDK 映像可能沒有）。 */
    val kernel = File(root, "kernel")

    val binderSocket = File(run, "binder")
    val inputSocket = File(run, "input.sock")
    val flip = File(run, "flip")
    val creds = File(run, "creds")
    val framebuffer = File(tree, "dev/graphics/fb0")

    val installed: Boolean get() = info.isFile && File(tree, "init").isFile
}
