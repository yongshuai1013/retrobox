/*
 * RetroBox：抽象命名空間的 AF_UNIX socket 是整台手機（network namespace）共用的。
 * 客體的名稱加上每套客體專屬的前綴（環境變數 GUEST_ABSTRACT），多套客體同時
 * 執行時不會撞名，也不會連到手機自己的服務。
 */
#ifndef RB_ABSTRACT_H
#define RB_ABSTRACT_H

#include <sys/socket.h>

/* addr 的緩衝區至少要有 sizeof(struct sockaddr_un)。回傳新的長度。 */
socklen_t rb_abstract_to_host(void *addr, socklen_t len);
socklen_t rb_abstract_to_guest(void *addr, socklen_t len);

#endif
