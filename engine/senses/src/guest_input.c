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
// Changed: 2026-08-29 … 2026-10-11

// guest_input.c — поддельный сенсорный экран гостя: /dev/input/event0.
//
// ★ Форк glue_input.c из более ранней нашей работы, где ввод уже
// отработан на этом же телефоне. Отличий ровно три, и все — от того, что здесь
// гость 2.3 и 32-битный, а шим живёт ВНУТРИ qemu, а не в гостевом процессе:
//
//   1. запись `struct input_event` у 32-битного гостя — 16 БАЙТ (две 32-битные
//      половины времени, u16 тип, u16 код, s32 значение), а не 24;
//   2. протокол мультитача — «A» (пакет пальца завершается SYN_MT_REPORT), а не
//      «B» (слоты). ABS_MT_SLOT в 2.3 не знает НИКТО: слоты появились в ядре
//      2.6.38 и в Android 4.0. Объявив слот, мы получили бы устройство, все
//      события которого InputReader молча выбрасывает;
//   3. ioctl приходит с ГОСТЕВЫМ адресом (abi_ulong), его надо переводить.
//
// Устройство. У гостя в /dev/input лежит пустой файл event0 — он нужен только
// затем, чтобы EventHub нашёл устройство при обходе каталога (scan_dir). Само
// открытие перехватываем здесь: гостю отдаётся конец пары сокетов, а второй
// конец кормит поток-переносчик, читающий сокет приложения (путь в GUEST_INPUT).
// Всё, что приложение туда напишет, гость читает как поток событий с экрана.
//
// ★ Сеансы и переносчики — guest_input_pump.h (Р-119): переносчик живёт, пока жив
// гостевой конец пары (закрытие любым путём, а не только close), и сразу после
// подключения шлёт приложению приветствие со знаком сеанса — приложение различает
// клиентов по сеансу, а не по процессу.
//
// ⚠️ Пара сокетов нужна именно ради ГРАНИЦ записей, и здесь это важнее, чем у
// донора: EventHub 2.3 читает по ОДНОМУ событию за раз (`read(fd, &iev,
// sizeof(iev))`). Отдай мы гостю прямое соединение с приложением — любое
// дробление потока привело бы к чтению неполного события, а «лишние» байты
// EventHub выбрасывает вместе с жалобой «could not get event (wrong size)».
// Поток сдвинулся бы на несколько байт НАВСЕГДА. Переносчик копит байты и
// отдаёт гостю только целые события.
//
// ⚠️ BTN_TOUCH в наборе возможностей объявлен, но НЕ ШЛЁТСЯ. В 2.3
// MultiTouchInputMapper::process разбирает только EV_ABS и EV_SYN, а EV_KEY на
// том же устройстве достаётся KeyboardInputMapper — и BTN_TOUCH (код 0x14a) ни
// в одном .kl прошивки не описан, так что каждое касание превращалось бы в
// пару «неизвестных клавиш».
//
// ★ Клавиши идут ТЕМ ЖЕ устройством: коды из раскладки прошивки (BACK 158,
// HOME 172, MENU 139, SEARCH 217, громкость 114/115, питание 116). Устройство
// от этого становится в глазах EventHub ещё и клавиатурой — это нормально и
// так устроены настоящие телефоны. ⚠️ Букв в наборе НЕТ намеренно: EventHub
// проверяет наличие скан-кода клавиши «Q» и, найдя его, объявляет устройство
// АЛФАВИТНОЙ клавиатурой — а тогда framework считает, что у телефона есть
// физическая клавиатура, и не показывает экранную.

#include "qemu/osdep.h"
#include "qemu.h"
#include "user-internals.h"

#include <pthread.h>
#include <poll.h>
#include <linux/input.h>

#include "guest_input.h"
#include "guest_input_pump.h"
#include "guest_fs.h"

/*
 * ⚠️ Разбор номера ioctl — свой.
 *
 * <linux/input.h> у musl даёт САМИ номера (EVIOCG*), но не даёт макросов,
 * которыми их разбирают: _IOC_NR и _IOC_SIZE живут в <asm/ioctl.h>, а он сюда
 * не попадает. Компилятор считает их обычными функциями и молчит до самой
 * сборки, а падает ЛИНКОВЩИК:
 *
 *   guest_input.c:339: undefined reference to `_IOC_NR'
 *
 * Раскладка одна и та же на arm, arm64 и во всей asm-generic: номер — младшие
 * восемь бит, размер — четырнадцать бит начиная с шестнадцатого.
 */
#ifndef _IOC_NR
#define _IOC_NR(n)   (((n) >> 0) & 0xff)
#endif
#ifndef _IOC_SIZE
#define _IOC_SIZE(n) (((n) >> 16) & 0x3fff)
#endif

#ifndef BUS_VIRTUAL
#define BUS_VIRTUAL 0x06
#endif
#ifndef INPUT_PROP_DIRECT
#define INPUT_PROP_DIRECT 0x01
#endif

/*
 * Экран гостя. ⚠️ Те же числа, что в guest_fb.c и в Vm.FB_*: пределы осей
 * объявляются ровно по экрану, и InputReader кладёт координаты на дисплей один
 * к одному, без масштабирования. Разойдутся — палец поедет.
 *
 * ★ Числа берутся из окружения — из тех же GUEST_FB_W/GUEST_FB_H, что и кадр
 * (см. шапку guest_fb.c). Один двоичный файл qemu обслуживает любую прошивку,
 * а экраны у них разные: 480x800, 540x960 и другие. Отдельно
 * переопределить можно через GUEST_IN_W/GUEST_IN_H, но по умолчанию сенсор обязан
 * совпадать с экраном: InputReader кладёт координаты на дисплей один к одному.
 */
static int in_geom_done;
static int in_w = 480, in_h = 800;

static int in_env(const char *a, const char *b, int dflt)
{
    const char *s = getenv(a);
    if (!s || !*s) {
        s = getenv(b);
    }
    if (!s || !*s) {
        return dflt;
    }
    int v = atoi(s);
    return v > 0 ? v : dflt;
}

static void in_geom_init(void)
{
    if (in_geom_done) {
        return;
    }
    in_geom_done = 1;
    in_w = in_env("GUEST_IN_W", "GUEST_FB_W", in_w);
    in_h = in_env("GUEST_IN_H", "GUEST_FB_H", in_h);
}

#define IN_W (in_geom_init(), in_w)
#define IN_H (in_geom_init(), in_h)

/* Запись событий гостя: 16 байт у 32-битного (i32 время), 24 у 64-битного
 * (i64 время — struct input_event ядра arm64). RetroBox arm64. */
#if defined(TARGET_AARCH64)
struct guest_ev32 {
    int64_t sec;
    int64_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
QEMU_BUILD_BUG_ON(sizeof(struct guest_ev32) != 24);
#else
struct guest_ev32 {
    int32_t sec;
    int32_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
QEMU_BUILD_BUG_ON(sizeof(struct guest_ev32) != 16);
#endif

/* Переносчик берёт размер события из своего заголовка — он обязан совпасть. */
QEMU_BUILD_BUG_ON(GI_EVSZ != sizeof(struct guest_ev32));

static void in_path_init(void)
{
    static int done;

    if (done) {
        return;
    }
    done = 1;
    const char *e = getenv("GUEST_INPUT");
    if (e && *e) {
        gi_set_path(e);
    }
}

/*
 * Однопальцевый режим (GUEST_INPUT_ST=1).
 *
 * Зачем он есть. Мультитач «A» — правильный путь, но framework здесь не
 * чистый AOSP: оболочка изготовителя на 2.3 несёт свой InputReader, и если он
 * по какой-то причине не принимает наши пакеты, старый однопальцевый протокол
 * (ABS_X/ABS_Y + BTN_TOUCH) обходит весь MT-разбор целиком. Для локскрина и
 * рабочего стола одного пальца достаточно.
 *
 * ⚠️ Переключается ТОЛЬКО до запуска системы: EventHub опрашивает устройство
 * один раз, при обходе /dev/input.
 *
 * ★ Р-145: сам он нужен не только руками. Android 1.5/1.6 мультитача не знают:
 * их EventHub (libui) считает экраном устройство с ABS_X и ABS_Y, а устройство с
 * одними ABS_MT_* — клавиатурой (`classes=0x1` в журнале гостя), и касания до
 * гостя не доходят. Переменную ставит стенд (Vm.guestTouchEnv) по УЛИКЕ в
 * прошивке — в ней нет разбора мультитача, — а не по номеру поколения;
 * `cmd st:1|0` перекрывает улику, `cmd st:auto` возвращает её.
 */
/* 1.6 以前拆兩裝置：event0 純觸控、event1 純鍵盤。合併裝置
 * classes=keyboard|touchscreen 時，舊 EventHub 把它當第一支
 * 鍵盤映射 publicID=0，KeyInputQueue 只登記 id=0，觸控事件
 * 的 deviceId 對不上整批丟（1.1 diag 20261227-1739：螢幕
 * on=true、guest-touch.kl 載入、鍵與觸控一起死；真機 G1
 * 本來就是觸控與鍵盤分開兩支）。host input 廣播給兩個
 * pump，各裝置只宣告自己那半能力，另一半事件被 EventHub
 * 依 classes 自然忽略。kind: 0=觸控/合併, 1=鍵盤。 */
static signed char in_kind[4096];
static int in_fd_kind(int fd)
{
    return (fd >= 0 && fd < 4096) ? in_kind[fd] : 0;
}

static int in_single(void)
{
    static int val = -1;

    if (val < 0) {
        const char *e = getenv("GUEST_INPUT_ST");
        val = (e && *e && *e != '0') ? 1 : 0;
    }
    return val;
}

/*
 * Сеансы и переносчики — в guest_input_pump.h (Р-119): без qemu, его гоняет Мак
 * (native/test/test_input.c). Там же — почему переносчик следит за своим концом пары
 * (закрытие гостевого описателя ЛЮБЫМ путём, не только close) и что за приветствие он
 * шлёт стенду сразу после подключения.
 */
/*
 * RetroBox TWRP: 相對名開檔的 dirfd 是不是客體的 /dev/input。
 *
 * Android EventHub 用絕對路徑 /dev/input/event0 開裝置，舊攔截只認
 * 這一種；TWRP minuitwrp 的 ev_init 卻是 opendir("/dev/input") 後
 * openat(dirfd(dir), de->d_name, O_RDONLY)，傳進攔截點的 fname 只剩
 * 裸名 "event0"。攔截漏掉就落到 GuestRunner 種的空普通檔，vk_init
 * 第一槍 ioctl(EVIOCGNAME) 在普通檔上失敗，recovery.log 印
 * "Unable to query event object."，那支 fd 之後 poll 的是空檔、
 * 永遠沒有事件——畫面全對、觸控全死（2026-12-27 diag：
 * twrp-open.log 只有 open event0 (relative)、零行 input ioctl）。
 *
 * 裸名不能無條件認：客體任何目錄下都可能有叫 event0 的真檔。
 * dirfd 是宿主 fd（qemu linux-user 客體/宿主 fd 同號），readlink
 * /proc/self/fd/<dirfd> 拿到宿主目錄，尾巴是 /dev/input 才算
 * （recovery 樹 .../recovery/dev/input、系統樹 .../tree/dev/input
 * 都合）。AT_FDCWD 時看 cwd，同判準。
 */
#ifndef AT_FDCWD
#define AT_FDCWD -100
#endif
static int in_dir_is_dev_input(int dirfd)
{
    char linkpath[64];
    char target[4096];
    ssize_t n;

    if (dirfd == AT_FDCWD) {
        snprintf(linkpath, sizeof linkpath, "/proc/self/cwd");
    } else if (dirfd >= 0) {
        snprintf(linkpath, sizeof linkpath, "/proc/self/fd/%d", dirfd);
    } else {
        return 0;
    }
    n = readlink(linkpath, target, sizeof target - 1);
    if (n <= 0) {
        return 0;
    }
    target[n] = '\0';
    const char *suffix = "/dev/input";
    size_t tlen = strlen(target);
    size_t slen = strlen(suffix);
    return tlen >= slen && strcmp(target + tlen - slen, suffix) == 0;
}

int guest_input_try_open(int dirfd, const char *path, int *fd)
{
    if (!path) {
        return 0;
    }
    const char *rel = path;
    if (strncmp(rel, "./", 2) == 0) {
        rel += 2;
    }
    int is_keys = in_single() &&
        (strcmp(path, "/dev/input/event1") == 0 ||
         (strcmp(rel, "event1") == 0 && in_dir_is_dev_input(dirfd)));
    if (!is_keys && strcmp(path, "/dev/input/event0") != 0 &&
        !(strcmp(rel, "event0") == 0 && in_dir_is_dev_input(dirfd))) {
        if (strcmp(rel, "event0") == 0) {
            /* 近失入誌：裸名 event0 但 dirfd 不是 /dev/input，
             * 下一場 diag 直接看得出是沒攔到還是攔錯。 */
            guest_twrp_log("input open MISS relative event0 dirfd=%d "
                           "(dirfd not .../dev/input)", dirfd);
        }
        return 0;
    }
    guest_twrp_log("input open MATCH path=%s dirfd=%d geom=%dx%d",
                   path, dirfd, IN_W, IN_H);
    in_path_init();
    if (!g_gi_path[0]) {
        /* Приложение путь не задало — устройства нет. Честный отказ лучше
         * немого устройства: в гостевом логе будет видно, чего не хватает. */
        errno = ENOENT;
        *fd = -1;
        return 1;
    }
    /* ⚠️ Пара — с CLOEXEC: описатель поддельного экрана не должен переживать
     * execve — иначе он утёк бы в каждый порождённый прошивкой процесс. */
    if (gi_open_kind(fd, in_single() ? (is_keys ? 1 : 0) : -1) < 0) {
        *fd = -1;
    }
    if (*fd >= 0 && *fd < 4096) {
        in_kind[*fd] = is_keys ? 1 : 0;
    }
    guest_twrp_log("input open fd=%d kind=%s", *fd,
                   is_keys ? "keys" : "touch");
    return 1;
}

static void bit_set(uint8_t *b, size_t cap, unsigned n)
{
    if (n / 8 < cap) {
        b[n / 8] |= (uint8_t)(1u << (n % 8));
    }
}

/*
 * Клавиши, которые объявляет устройство. Коды — из qwerty.kl прошивки; там же
 * у HOME и громкости стоит WAKE, поэтому они будят экран.
 *
 * ⚠️ Букв здесь нет намеренно (см. шапку): EventHub ищет скан-код «Q» и по
 * нему объявляет устройство алфавитной клавиатурой.
 */
static const unsigned in_keys[] = {
    KEY_BACK,          /* 158 */
    /*
     * ★★★ «Домой» — это 172 (KEY_HOMEPAGE), а НЕ 102.
     *
     * В Generic.kl прошивки стоит `key 102 MOVE_HOME` — это «в начало строки»
     * из текстового редактирования, и снаружи нажатие выглядело как выделение
     * объекта на рабочем столе вместо возврата домой. Домой ведёт `key 172
     * HOME`. Объявляем ОБА: 102 стоит копейки, а на другой прошивке раскладка
     * может оказаться иной.
     */
    KEY_HOME,          /* 102 — MOVE_HOME в Generic.kl */
    KEY_HOMEPAGE,      /* 172 — вот это и есть «Домой» */
    KEY_MENU,          /* 139 */
    KEY_SEARCH,        /* 217 */
    KEY_VOLUMEDOWN,    /* 114 */
    KEY_VOLUMEUP,      /* 115 */
    KEY_POWER,         /* 116 */
    143,               /* 假喚醒鍵（keylayout UNKNOWN WAKE_DROPPED） */
};

/* Ответ на EVIOCG* — 1, если обработали. arg — ГОСТЕВОЙ адрес. */
int guest_input_ioctl(int fd, unsigned long req, abi_ulong arg, abi_long *ret)
{
    /* ★ Номер признаётся, только если за ним ТОТ ЖЕ сокет (Р-119): номер, закрытый мимо
     * перехвата, ядро отдаёт другому файлу, и его ioctl — не наши. */
    if (!gi_owns(fd)) {
        return 0;
    }
    unsigned nr = _IOC_NR(req);
    size_t sz = _IOC_SIZE(req);
    void *host = arg ? g2h_untagged(arg) : NULL;

    /* RetroBox TWRP: ev_init виден по одному ioctl за раз (GUEST_TWRP_LOG). */
    guest_twrp_log("input ioctl fd=%d nr=0x%02x sz=%zu geom=%dx%d",
                   fd, nr, sz, IN_W, IN_H);

    *ret = 0;

    /* Версия протокола. ⚠️ Обязательна: EventHub 2.3 на отказе бросает
     * устройство целиком («could not get driver version»). */
    if (nr == _IOC_NR(EVIOCGVERSION)) {
        if (host) {
            int v = EV_VERSION;
            memcpy(host, &v, sizeof v < sz ? sizeof v : sz);
        }
        return 1;
    }
    /* Кто мы такие. Тоже обязательно — отказ бросает устройство. */
    if (nr == _IOC_NR(EVIOCGID)) {
        if (host) {
            struct input_id id = { .bustype = BUS_VIRTUAL, .vendor = 0x0bb4,
                                   .product = 0x0c02, .version = 1 };
            memcpy(host, &id, sizeof id < sz ? sizeof id : sz);
        }
        return 1;
    }
    /*
     * Имя. По нему EventHub ищет раскладку «<имя>.kl» в /system/usr/keylayout;
     * такого файла нет, и берётся qwerty.kl — а в ней описаны ровно те коды,
     * которые мы объявляем.
     *
     * ⚠️ Без пробелов: EventHub заменяет их подчёркиваниями, и имя файла
     * разошлось бы с тем, что видно в логе.
     */
    if (nr == _IOC_NR(EVIOCGNAME(0))) {
        const char *nm = in_fd_kind(fd) ? "guest-keys" : "guest-touch";
        size_t n = strlen(nm) + 1;

        if (host && sz) {
            if (n > sz) {
                n = sz;
            }
            memcpy(host, nm, n);
        }
        *ret = (abi_long)n;
        return 1;
    }
    if (nr == _IOC_NR(EVIOCGPHYS(0))) {
        const char *nm = in_fd_kind(fd) ? "guestvm/input1" : "guestvm/input0";
        size_t n = strlen(nm) + 1;

        if (host && sz) {
            if (n > sz) {
                n = sz;
            }
            memcpy(host, nm, n);
        }
        *ret = (abi_long)n;
        return 1;
    }
    /* Серийного номера у нас нет — так отвечает и большинство настоящих. */
    if (nr == _IOC_NR(EVIOCGUNIQ(0))) {
        errno = ENOENT;
        *ret = -1;
        return 1;
    }
    /*
     * Свойства устройства. В 2.3 их не спрашивают вовсе (EVIOCGPROP появился
     * в ядре 2.6.36), но ответ безвреден: DIRECT значит «палец касается самого
     * экрана», а не тачпада.
     */
    if (nr == _IOC_NR(EVIOCGPROP(0))) {
        if (host && sz) {
            memset(host, 0, sz);
            bit_set((uint8_t *)host, sz, INPUT_PROP_DIRECT);
        }
        *ret = (abi_long)sz;
        return 1;
    }
    /* Наборы возможностей: по ним EventHub и решает, что это мультитач. */
    if (nr >= _IOC_NR(EVIOCGBIT(0, 0)) && nr <= _IOC_NR(EVIOCGBIT(EV_MAX, 0))) {
        unsigned ev = nr - _IOC_NR(EVIOCGBIT(0, 0));

        /*
         * ⚠️★ Возвращаем ДЛИНУ МАСКИ, а не запрошенный размер.
         *
         * Так делает настоящее ядро, и на этом построен обход у getevent: он
         * зовёт EVIOCGBIT с растущим размером, пока ответ не окажется МЕНЬШЕ
         * запрошенного, — так он узнаёт настоящую длину. Отвечая «сколько
         * просили», мы отправляли его в цикл, который заканчивался только
         * переполнением четырнадцатибитного поля размера в номере ioctl, и
         * `getevent -p` печатал пустой список возможностей при полностью
         * исправном устройстве.
         *
         * EventHub 2.3 на возврат не смотрит вовсе — поэтому опознание
         * устройства работало и с неверным ответом.
         */
        size_t len;
        switch (ev) {
        case 0:       len = (EV_MAX + 8) / 8;  break;
        case EV_KEY:  len = (KEY_MAX + 8) / 8; break;
        case EV_REL:  len = (REL_MAX + 8) / 8; break;
        case EV_ABS:  len = (ABS_MAX + 8) / 8; break;
        case EV_MSC:  len = (MSC_MAX + 8) / 8; break;
        case EV_SW:   len = (SW_MAX + 8) / 8;  break;
        case EV_LED:  len = (LED_MAX + 8) / 8; break;
        case EV_SND:  len = (SND_MAX + 8) / 8; break;
        case EV_REP:  len = (REP_MAX + 8) / 8; break;
        default:      len = 0;                 break;
        }
        if (sz > len) {
            sz = len;
        }
        if (host && sz) {
            uint8_t *b = (uint8_t *)host;

            memset(b, 0, sz);
            if (ev == 0) {                    /* какие типы событий бывают */
                bit_set(b, sz, EV_SYN);
                bit_set(b, sz, EV_KEY);
                if (!in_fd_kind(fd)) {
                    bit_set(b, sz, EV_ABS);
                }
            } else if (ev == EV_KEY) {
                if (!in_single() || !in_fd_kind(fd)) {
                    bit_set(b, sz, BTN_TOUCH);
                }
                if (!in_single() || in_fd_kind(fd)) {
                    for (unsigned i = 0; i < ARRAY_SIZE(in_keys); i++) {
                        bit_set(b, sz, in_keys[i]);
                    }
                }
            } else if (ev == EV_ABS && in_single() && !in_fd_kind(fd)) {
                /* Однопальцевый: EventHub увидит ABS_X/ABS_Y и BTN_TOUCH и
                 * заведёт SingleTouchInputMapper вместо мультитачевого.
                 * RetroBox: ABS_TOOL_WIDTH тоже — KeyInputQueue 1.x грузит
                 * его как Size (без него в журнале «Size: unknown values»,
                 * diag 20261227-1156), а настоящий Synaptics RMI (G1)
                 * шлёт его в каждом отчёте; хост шлёт синхронно
                 * (InputEvents.kt singleTouch). */
                bit_set(b, sz, ABS_X);
                bit_set(b, sz, ABS_Y);
                bit_set(b, sz, ABS_PRESSURE);
                bit_set(b, sz, ABS_TOOL_WIDTH);
            } else if (ev == EV_ABS) {
                /* ⚠️ Только оси протокола «A». ABS_MT_SLOT здесь был бы ядом:
                 * 2.3 его не понимает, а некоторые проверки на него смотрят. */
                bit_set(b, sz, ABS_MT_POSITION_X);
                bit_set(b, sz, ABS_MT_POSITION_Y);
                bit_set(b, sz, ABS_MT_TOUCH_MAJOR);
                /* ★ WIDTH_MAJOR объявляют и настоящие драйверы сенсоров тех
                 * лет (контроллеры сенсорных панелей и родня): TOUCH_MAJOR они шлют как силу
                 * нажатия, WIDTH_MAJOR как размер пятна. Держим набор осей ровно
                 * таким, каким его видел бы framework на живом телефоне. */
                bit_set(b, sz, ABS_MT_WIDTH_MAJOR);
                bit_set(b, sz, ABS_MT_PRESSURE);
                bit_set(b, sz, ABS_MT_TRACKING_ID);
            }
        }
        *ret = (abi_long)sz;
        return 1;
    }
    /*
     * Пределы осей. Ставим ровно экран гостя — тогда
     * TouchInputMapper::configureSurface получает масштаб 1.0 и переносит
     * координаты на дисплей без искажения.
     *
     * ⚠️ Незаявленные оси отдаём НУЛЯМИ и успехом, а не отказом: 2.3 считает
     * ось несуществующей по признаку minimum == maximum, а на отказ ioctl
     * пишет предупреждение в лог для каждой из полудюжины осей, которые
     * спрашивает MultiTouchInputMapper::configureRawAxes.
     *
     * ⚠️ Размер берём из самого номера: у гостя 2.3 в struct input_absinfo
     * может не быть поля resolution (оно появилось в ядре 2.6.31), и структура
     * там короче нашей.
     */
    if (nr >= _IOC_NR(EVIOCGABS(0)) && nr <= _IOC_NR(EVIOCGABS(ABS_MAX))) {
        unsigned ax = nr - _IOC_NR(EVIOCGABS(0));
        struct input_absinfo ai;

        memset(&ai, 0, sizeof ai);
        switch (ax) {
        case ABS_X:
        case ABS_MT_POSITION_X:
            ai.maximum = IN_W - 1;
            break;
        case ABS_Y:
        case ABS_MT_POSITION_Y:
            ai.maximum = IN_H - 1;
            break;
        case ABS_PRESSURE:
            ai.maximum = 255;
            break;
        case ABS_TOOL_WIDTH:
            ai.maximum = 15;      /* Synaptics RMI: w — четыре бита */
            break;
        case ABS_MT_TOUCH_MAJOR:
        case ABS_MT_WIDTH_MAJOR:
        case ABS_MT_PRESSURE:
            ai.maximum = 255;
            break;
        case ABS_MT_TRACKING_ID:
            ai.maximum = 31;      /* MAX_POINTER_ID в 2.3 равен 31 */
            break;
        default:
            break;                /* нули: ось «не существует» */
        }
        if (host) {
            memcpy(host, &ai, sizeof ai < sz ? sizeof ai : sz);
        }
        return 1;
    }
    /* Текущее состояние клавиш, переключателей и светодиодов — всё по нулям.
     * ⚠️ Особенно переключателей: единица в SW_LID означала бы «крышка
     * закрыта», и PowerManager погасил бы экран сразу после загрузки. */
    if (nr == _IOC_NR(EVIOCGKEY(0)) || nr == _IOC_NR(EVIOCGSW(0)) ||
        nr == _IOC_NR(EVIOCGLED(0))) {
        if (host && sz) {
            memset(host, 0, sz);
        }
        *ret = (abi_long)sz;
        return 1;
    }
    /* Согласия: захват устройства и выбор часов. 2.3 их не просит, но пусть. */
    if (nr == _IOC_NR(EVIOCGRAB)) {
        return 1;
    }
    /* Остальное честно отклоняем: EventHub такие отказы переносит спокойно. */
    errno = EINVAL;
    *ret = -1;
    return 1;
}

void guest_input_close(int fd)
{
    /* Номер больше не наш. Переносчик уйдёт сам, как только закроется последняя копия
     * гостевого конца (Р-119, guest_input_pump.h). */
    gi_close(fd);
}
