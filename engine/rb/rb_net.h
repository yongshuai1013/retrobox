// SPDX-License-Identifier: GPL-2.0-or-later
//
// RetroBox 對 QEMU linux-user 的網路相關補充（搭配 native/radiod）。
#ifndef RB_NET_H
#define RB_NET_H

/*
 * 客體目前沒有任何網路（WiFi 與行動數據都斷線）而目的地不是本機時回傳 true，
 * 呼叫端應回 ENETUNREACH。GUEST_NETGATE 指向一個 1 位元組檔案，radiod 寫 '1'/'0'。
 * addr 是已轉成主機格式的 sockaddr。
 */
bool rb_net_blocked(const void *addr, size_t len);

/*
 * 介面與路由 ioctl：客體的 eth0（WiFi）與 rmnet0（行動數據）不存在於主機。
 * 查詢回覆虛擬值；設定類（SIOCADDRT、SIOCSIFFLAGS…）一律回報成功而不送到
 * 主機核心。回傳 true 表示已處理。
 */
bool rb_net_ioctl(int cmd, abi_long arg, abi_long *ret);

/*
 * 藍牙 socket：HCI 是假的描述元（ioctl 在 rb_hci_ioctl）；L2CAP／SCO／RFCOMM
 * 用一個沒有人連得上的 AF_UNIX socket 頂替，accept() 就一直阻塞。
 * -1 表示不是我們要處理的。
 */
int rb_bt_socket(int domain, int type, int protocol);
bool rb_hci_ioctl(int fd, int cmd, abi_long arg, abi_long *ret);
/*
 * Bluedroid 的 HCI 傳輸節點（/dev/smd2、/dev/smd3、/dev/ttyHS0）：
 * 改接引擎的假 HCI 控制器（rb_net.c）。*ret 是 fd 或負的 target errno。
 * 回傳 true 表示已處理；沒設 GUEST_HCI 時回傳 false，照原本路徑走。
 */
bool rb_bt_open(const char *path, int flags, int *ret);
/* 以下回傳 true 表示 fd 是替身，結果放在 *ret。 */
bool rb_bt_bind(int fd, abi_long *ret);
bool rb_bt_connect(int fd, abi_long *ret);
bool rb_bt_setsockopt(int fd, int level, abi_long *ret);
bool rb_bt_getsockopt(int fd, int level, abi_ulong optval, abi_ulong optlen,
                      abi_long *ret);
void rb_bt_close(int fd);

/* insmod / rmmod：只維護 GUEST_MODULES（假的 /proc/modules）。 */
abi_long rb_module_insert(void);
abi_long rb_module_delete(abi_ulong name);

#endif
