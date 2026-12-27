// SPDX-License-Identifier: GPL-2.0-or-later
//
// RetroBox：客體 VpnService 的引擎端（主機端是 native/radiod/vpn.cpp）。
// 只有設定了 GUEST_VPN=<radiod 的 vpn 目錄> 才生效。
#ifndef RB_VPN_H
#define RB_VPN_H

/* tunN 的客體介面索引（radiod 端相同）。guest_net.c 的 GETLINK dump
 * 用它廣告 tun*（4.4 netd fork 的 /system/bin/ip 靠 dump 快取查 tun0）。 */
#ifndef RB_TUN_INDEX
#define RB_TUN_INDEX 20
#endif

/* 開 /dev/tun、/dev/net/tun：改接 radiod。*ret 是 fd 或負的 target errno。 */
bool rb_vpn_open(const char *path, int flags, int *ret);
/* TUN ioctl，以及 tunN 介面的位址／路由 ioctl。回傳 true 表示已處理。 */
bool rb_vpn_ioctl(int fd, int cmd, abi_long arg, abi_long *ret);

/* netd 的核心事件 socket 換成一對 AF_UNIX；不處理時回傳 -1。 */
int rb_vpn_socket(int domain, int type, int protocol);
bool rb_vpn_bind(int fd, abi_long *ret);
/* netd 事件 socket 的 recvmsg：補上「來自核心」的位址與 root 憑證。 */
void rb_vpn_recvmsg(int fd, struct msghdr *msg, socklen_t namecap, size_t controlcap);
void rb_vpn_close(int fd);
/* write() 回 EAGAIN 時：fd 是 TUN 就回傳 true（真的 TUN 只會丟封包）。 */
bool rb_vpn_drop(int fd);

/* VpnService.protect()：以 SO_PRIORITY 做記號。回傳 true 表示已處理。 */
bool rb_vpn_setsockopt(int fd, int level, int optname, abi_ulong optval,
                       socklen_t optlen, abi_long *ret);
/* getsockopt(SO_MARK) 讀回：setsockopt 已在本行程假答成功時回存的 mark；
 * 別的行程（fwmarkd 所在的 netd）標過、又由 SO_PRIORITY 記住 protect
 * 的 socket，合成 protectedFromVpn 位元。回傳 true 表示已處理。 */
bool rb_vpn_getsockopt(int fd, int level, int optname, abi_ulong optval,
                       abi_ulong optlen, abi_long *ret);
/*
 * 客體 netlink 路由／規則寫入（RTM_NEW/DELROUTE、RTM_NEW/DELRULE、
 * RTM_NEW/DELADDR）：由 guest_net_answer 在假答成功前呼叫，把 netd 的
 * fwmark 二級表程式化（4.4 的 interface fwmark rule/route/exempt 會
 * fork /system/bin/ip 送 RTM_NEWROUTE/NEWRULE；5.0+ netd 直接送）翻成
 * radiod 的 route/exempt/if 指令。msg 是客體 netlink 位元組序（LE）。 */
void rb_vpn_netlink(const void *msg, size_t len);

/*
 * connect／sendto 的目的地：
 *   RB_VPN_DIRECT    不變（照原本處理）
 *   RB_VPN_ROUTED    addr 已改成本機代理埠
 *   RB_VPN_PROTECTED 受 protect() 保護，原樣直連（不要再改導 DNS 等）
 *   < 0              target errno
 */
enum { RB_VPN_DIRECT = 0, RB_VPN_ROUTED = 1, RB_VPN_PROTECTED = 2 };
int rb_vpn_route(int fd, void *addr, size_t len);
/* recvfrom／getpeername：代理埠換回原本的位址。 */
bool rb_vpn_restore(void *addr, size_t len);

#endif
