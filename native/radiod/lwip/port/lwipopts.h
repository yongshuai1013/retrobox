// SPDX-License-Identifier: GPL-2.0-or-later
// radiod 的 lwIP 設定：單執行緒（NO_SYS）、只有虛擬的點對點介面（VPN 的 TUN）。
#ifndef RB_LWIPOPTS_H
#define RB_LWIPOPTS_H

#define NO_SYS                          1
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0

#define MEM_LIBC_MALLOC                 1
#define MEMP_MEM_MALLOC                 1
#define MEM_ALIGNMENT                   8

#define LWIP_IPV4                       1
#define LWIP_IPV6                       1
#define LWIP_ARP                        0
#define LWIP_ETHERNET                   0
#define LWIP_DHCP                       0
#define LWIP_AUTOIP                     0
#define LWIP_ACD                        0
#define LWIP_IGMP                       0
#define LWIP_DNS                        0
#define LWIP_RAW                        0
#define LWIP_ICMP                       1
#define LWIP_ICMP6                      1
#define LWIP_IPV6_MLD                   0
#define LWIP_IPV6_AUTOCONFIG            0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT   0
#define LWIP_IPV6_DUP_DETECT_ATTEMPTS   0
#define LWIP_IPV6_SCOPES                0
#define IP_FORWARD                      0
#define IP_FRAG                         1
#define IP_REASSEMBLY                   1
#define IP_REASS_MAX_PBUFS              256
#define LWIP_IPV6_FRAG                  1
#define LWIP_IPV6_REASS                 1
#define IPV6_FRAG_COPYHEADER            1      // 64 位元指標放不進分段標頭

#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define TCP_MSS                         8960   // 實際以介面 MTU 為上限
#define TCP_WND                         (512 * 1024)
#define LWIP_WND_SCALE                  1
#define TCP_RCV_SCALE                   4
#define TCP_SND_BUF                     (512 * 1024)
#define TCP_SND_QUEUELEN                1024
#define TCP_SNDLOWAT                    16384
#define TCP_QUEUE_OOSEQ                 1
#define LWIP_TCP_SACK_OUT               1
#define LWIP_TCP_TIMESTAMPS             1
#define LWIP_TCP_KEEPALIVE              1
#define LWIP_CALLBACK_API               1

#define LWIP_STATS                      0
#define LWIP_SINGLE_NETIF               0
#define LWIP_HAVE_LOOPIF                0
#define LWIP_NETIF_LOOPBACK             0
#define LWIP_CHECKSUM_CTRL_PER_NETIF    0

#define LWIP_RAND()                     ((u32_t)random())

#endif
