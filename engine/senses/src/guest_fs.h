// SPDX-License-Identifier: GPL-2.0-or-later
//
// ★ PART OF A MODIFIED QEMU. This file was ADDED to the QEMU sources
// (linux-user) by the ISTRATII_TECH SENSES project and is compiled into
// qemu-arm, therefore it is distributed under the terms of the GNU General
// Public License version 2 or (at your option) any later version.
//
// Full licence text: see COPYING in the project root.
// Everything changed in QEMU is listed in NOTICE.
//
// Copyright (c) 2026 istratiitech <https://github.com/istratiitech>
// Changed: 2026-08-29 … 2026-10-09

/* guest_fs.h — подмена сведений о разделе для гостя. */
#ifndef GUEST_FS_H
#define GUEST_FS_H

struct statfs;
void guest_fs_fake(const char *path, struct statfs *st);
/* Открытие по ГОСТЕВОМУ имени; [flags] — флаги открытия гостя (хозяйские: O_NONBLOCK, O_CLOEXEC, режим доступа). 1 — наш путь, в *fd результат. */
int guest_fs_try_open(const char *path, int flags, int *fd);
/* RetroBox TWRP: построчный журнал в файл из GUEST_TWRP_LOG (нет переменной — тишина).
 * Пишется открытием на каждую строку: гость может abort() в любой момент, буфер терять нельзя. */
void guest_twrp_log(const char *fmt, ...);
/* RetroBox TWRP: 客體每一次 open 的嘗試紀錄（GUEST_TWRP_LOG 有設才寫）。
 * 由 guest_binder_try_open 在 ashmem/input/alarm/fs 攔截之前呼叫，
 * 路徑不篩選，免得 /dev/ashmem、/dev/socket 等 open 在日誌裡隱形。 */
void guest_twrp_log_open(const char *gpath, int flags);

#endif
