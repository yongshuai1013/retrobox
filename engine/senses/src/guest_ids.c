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
// Changed: 2026-08-29 … 2026-10-05

/* guest_ids.c — личность гостевых процессов: СВОЙ учёт прав, а не хозяйский.
 *
 * Зачем это вообще. Прошивка — целая система, а не приложение. Её службы
 * объявляются в binder, а servicemanager пускает туда только root и AID_SYSTEM
 * (svc_can_register в его binder.c). Наши гостевые процессы наследуют uid
 * приложения (на телефоне это что-то вроде 10661), и SurfaceFlinger получал
 * отказ на регистрацию — снаружи это выглядело как «bootanimation ждёт службу
 * SurfaceFlinger», хотя SF работал и объявился. Поэтому гостю показываем root.
 *
 * ★ Почему учёт свой, а не хозяйские вызовы. Система не только СМОТРИТ на свои
 * права — она их МЕНЯЕТ. Зигота 2.3, порождая system_server, делает
 * prctl(PR_SET_KEEPCAPS), setgroups, setgid(1000), setuid(1000), capset. Ни
 * один из этих вызовов у процесса приложения на живом Android пройти не может:
 *
 *   E dalvikvm  cannot PR_SET_KEEPCAPS: Operation not permitted
 *   E dalvikvm  VM aborting
 *   D Zygote    Process 14623 terminated by signal (11)
 *
 * (PR_SET_KEEPCAPS отдаёт EPERM, потому что зигота САМОГО Android запирает
 * securebits у процессов приложений битом SECURE_KEEP_CAPS_LOCKED; qemu 8.2.2
 * пропускает этот prctl прямо в ядро, см. do_prctl.)
 *
 * Пускать эти вызовы к хозяину и не надо: понижение прав внутри гостя — его
 * внутреннее дело, ровно такое же, как номер его uid. Поэтому здесь заведена
 * модель учётных данных: гость их ставит и читает, а хозяйский процесс
 * остаётся тем, чем был. Права ХОЗЯИНА не меняются ни на байт: запрещённое
 * песочнице остаётся запрещённым, гость лишь видит согласованную картину.
 *
 * ⚠️ Модель ОДНА на процесс qemu и общая для всех гостевых потоков — так же,
 * как в ядре: учётные данные принадлежат процессу, а не потоку. При fork
 * копируется вместе с процессом qemu, что тоже верно. А вот execve через
 * патч 0005 перезапускает qemu заново, и модель начинается с GUEST_UID/GUEST_GID:
 * для нас это безвредно (execve делает только Dalvik ради dexopt, до всякой
 * смены личности), но знать об этом надо.
 *
 * Начальные значения — GUEST_UID/GUEST_GID, по умолчанию 0 (root).
 *
 * ★ Режим «init прошивки» (GUEST_FWINIT=1, патч 0079) выставляет личность СЛУЖБАМ
 * через execve: init делает setgid, setgroups, setuid и сразу execve службы. Как
 * ядро, личность должна пережить execve: guest_ids_child_env() отдаёт ТЕКУЩУЮ
 * модель строками окружения для ребёнка — GUEST_UID (настоящий), GUEST_EUID
 * (действующий), GUEST_GID, GUEST_EGID и GUEST_GROUPS (дополнительные группы
 * через запятую, «1004,1007»), а модель ребёнка читает их при старте. Без
 * GUEST_EUID/GUEST_EGID/GUEST_GROUPS всё как прежде; а без GUEST_FWINIT=1 модель
 * их не читает вовсе (задай их кто угодно — действующие номера равны настоящим,
 * групп нет).
 */
#include "qemu/osdep.h"
#include "qemu.h"
#include "guest_fwinit.h"
#include "user-internals.h"

#include "guest_ids.h"

typedef struct {
    uid_t ruid, euid, suid, fsuid;
    gid_t rgid, egid, sgid, fsgid;
    int ngroups;
    gid_t groups[GUEST_NGROUPS];
    /* Права: три набора по два слова (версия 3 UAPI). */
    uint32_t eff[2], perm[2], inh[2];
    /* ★ Ambient-набор (PR_CAP_AMBIENT): init 8.0 ставит права служб именно
     * через него — поднимает ambient до setuid, и набор переживает смену uid
     * и execve непривилегированной программы. Без него capset служб вида
     * `capabilities SYS_NICE` (hwcomposer/camera/sensors HAL) отвечает EPERM,
     * init пишет «cannot set capabilities for …» и уходит в reboot. */
    uint32_t amb[2];
    /* Bounding set: init роняет его cap_drop_bound() для служб с capabilities.
     * Нужен для пересечения с файловыми правами при execve (см. file caps). */
    uint32_t bset[2];
    int keepcaps;
    uint32_t securebits;
} GuestCreds;

static GuestCreds C;
static QemuMutex lock;
static bool inited;

/* Выкладывает личность соседям; определена ниже, зовётся уже из ids_init. */
static void creds_publish_locked(void);

/* SECBIT_KEEP_CAPS / SECBIT_NOROOT — числовые значения из linux/securebits.h. */
#ifndef SECBIT_KEEP_CAPS
#define SECBIT_KEEP_CAPS 2
#endif
#ifndef SECBIT_NOROOT
#define SECBIT_NOROOT 1
#endif

/* Ядро держит keep-caps в securebits; PR_SET_KEEPCAPS пишет тот же бит. */
static int keepcaps_now(void)
{
    return C.keepcaps || (C.securebits & SECBIT_KEEP_CAPS) != 0;
}

static int env_id(const char *name, int def)
{
    const char *e = getenv(name);

    if (!e || !*e) {
        return def;
    }
    return atoi(e);
}

/* GUEST_GROUPS=«1004,1007» — дополнительные группы; нет или пусто — ни одной. */
static int env_groups(gid_t *out, int max)
{
    const char *e = getenv("GUEST_GROUPS");
    int n = 0;

    while (e && *e && n < max) {
        char *end;
        long v = strtol(e, &end, 10);

        if (end == e) {
            break;
        }
        out[n++] = (gid_t)v;
        e = *end == ',' ? end + 1 : end;
    }
    return n;
}

/* Пара «число,число» из окружения (GUEST_AMB/GUEST_INH): нет переменной — нули. */
static void env_pair(const char *name, uint32_t *a, uint32_t *b)
{
    const char *e = getenv(name);
    char *end;

    *a = *b = 0;
    if (!e) {
        return;
    }
    *a = (uint32_t)strtoul(e, &end, 10);
    if (end && *end == ',') {
        *b = (uint32_t)strtoul(end + 1, NULL, 10);
    }
}

/* Как env_pair, но возвращает 1, если переменная была (даже «0,0»). */
static int env_pair_set(const char *name, uint32_t *a, uint32_t *b)
{
    if (!getenv(name)) {
        return 0;
    }
    env_pair(name, a, b);
    return 1;
}

/*
 * ★ File capabilities (security.capability из образа прошивки).
 * Некоторые бинари в образе несут права ФАЙЛОМ, а не строкой capabilities в
 * .rc: logd — CAP_SETGID+CAP_AUDIT_CONTROL, surfaceflinger — CAP_SYS_NICE,
 * run-as, webview_zygote64, hostapd, wi-fi HAL. Ядро при execve поднимает их
 * в permitted (cap_bprm_set_creds). Импортер прошивки пишет таблицу в
 * <guest>/filecaps.txt: путь<TAB>perm0<TAB>perm1<TAB>inh0<TAB>inh1<TAB>eff.
 * Без таблицы (7.x, старый импорт) — пусто, поведение прежнее.
 */
typedef struct FCap {
    char path[512];
    uint32_t perm[2];
    uint32_t inh[2];
    int eff;
} FCap;

#define FCAP_MAX 512
static FCap fcaps[FCAP_MAX];
static int nfcaps;
static bool fcaps_loaded;

static void fcap_load(void)
{
    const char *path;
    FILE *f;
    char line[1024];

    if (fcaps_loaded) {
        return;
    }
    fcaps_loaded = true;
    path = getenv("GUEST_FILECAPS");
    if (!path || !*path) {
        return;
    }
    f = fopen(path, "r");
    if (!f) {
        return;
    }
    while (fgets(line, sizeof line, f) && nfcaps < FCAP_MAX) {
        FCap *c = &fcaps[nfcaps];
        unsigned long v[5];
        char *save = NULL;
        char *tok;
        int i;

        memset(c, 0, sizeof *c);
        tok = strtok_r(line, "\t ", &save);
        if (!tok) {
            continue;
        }
        snprintf(c->path, sizeof c->path, "%s", tok);
        for (i = 0; i < 5; i++) {
            tok = strtok_r(NULL, "\t ", &save);
            if (!tok) {
                break;
            }
            v[i] = strtoul(tok, NULL, 10);
        }
        if (i < 5) {
            continue;
        }
        c->perm[0] = v[0];
        c->perm[1] = v[1];
        c->inh[0] = v[2];
        c->inh[1] = v[3];
        c->eff = v[4] != 0;
        nfcaps++;
    }
    fclose(f);
}

static const FCap *fcap_lookup(const char *guest_path)
{
    int i;

    if (!guest_path) {
        return NULL;
    }
    for (i = 0; i < nfcaps; i++) {
        if (strcmp(fcaps[i].path, guest_path) == 0) {
            return &fcaps[i];
        }
    }
    return NULL;
}

static void ids_init(void)
{
    if (inited) {
        return;
    }
    uint32_t amb0 = 0, amb1 = 0, inh0 = 0, inh1 = 0;
    uint32_t perm0 = 0, perm1 = 0, eff0 = 0, eff1 = 0;
    uint32_t bset0 = 0xffffffffu, bset1 = 0xffffffffu;
    int has_perm = 0, has_eff = 0;

    qemu_mutex_init(&lock);
    C.ruid = env_id("GUEST_UID", 0);
    C.rgid = env_id("GUEST_GID", 0);
    /*
     * ★ После execve ядро хранит настоящий и действующий номера как были, а
     * сохранённый и файловый делает равными действующему (файл без setuid).
     * Без GUEST_EUID/GUEST_EGID действующий равен настоящему — как прежде.
     * ⚠️ GUEST_EUID, GUEST_EGID и GUEST_GROUPS читаются ТОЛЬКО в режиме «init
     * прошивки» (GUEST_FWINIT=1, патч 0079): без него «как прежде» строго.
     */
    if (guest_fwinit()) {
        C.euid = C.suid = C.fsuid = env_id("GUEST_EUID", C.ruid);
        C.egid = C.sgid = C.fsgid = env_id("GUEST_EGID", C.rgid);
        C.ngroups = env_groups(C.groups, GUEST_NGROUPS);
        /* Ambient 與 inheritable 穿過 execve（見 guest_ids_child_env）。 */
        env_pair("GUEST_AMB", &amb0, &amb1);
        env_pair("GUEST_INH", &inh0, &inh1);
        /* ★ Permitted/effective/bounding после execve считает уже родитель
         * (guest_ids_child_env, правила cap_bprm_set_creds + file caps);
         * здесь только сидируем. Нет переменных — прежняя логика ниже. */
        has_perm = env_pair_set("GUEST_PERM", &perm0, &perm1);
        has_eff = env_pair_set("GUEST_EFF", &eff0, &eff1);
        env_pair_set("GUEST_BSET", &bset0, &bset1);
    } else {
        C.euid = C.suid = C.fsuid = C.ruid;
        C.egid = C.sgid = C.fsgid = C.rgid;
        C.ngroups = 0;
    }
    /*
     * У root полный набор прав. Иначе capget вернул бы нули, и проверка
     * «а есть ли у меня CAP_*» внутри гостя дала бы ложный отрицательный
     * ответ там, где на живом устройстве ответ положительный.
     */
    C.inh[0] = inh0;
    C.inh[1] = inh1;
    C.amb[0] = amb0;
    C.amb[1] = amb1;
    C.bset[0] = bset0;
    C.bset[1] = bset1;
    fcap_load();
    if (has_perm) {
        /* ★ Судьбу permitted решил execve родителя (file caps / ambient /
         * root-правило); GUEST_EFF без пары — effective равен permitted. */
        C.perm[0] = perm0;
        C.perm[1] = perm1;
        C.eff[0] = has_eff ? eff0 : perm0;
        C.eff[1] = has_eff ? eff1 : perm1;
    } else if (C.euid == 0) {
        C.eff[0] = C.eff[1] = 0xffffffffu;
        C.perm[0] = C.perm[1] = 0xffffffffu;
    } else {
        /*
         * ★ Ambient 穿越 execve：對普通（非 setuid）檔案，核心把 ambient 同時放進
         * permitted 與 effective。init 8.0 靠這個把服務權限帶過 setuid+exec
         * （logd 的 CAP_SYSLOG 等就是這樣進來的）；沒有它，子行程的 capset 會
         * 被模型自己的檢查擋成 EPERM。7.x 沒有 ambient（GUEST_AMB 不存在，
         * amb=0），行為跟以前一樣。
         */
        C.eff[0] = C.perm[0] = amb0;
        C.eff[1] = C.perm[1] = amb1;
    }
    C.keepcaps = 0;
    C.securebits = 0;
    inited = true;
    creds_publish_locked();
}

/*
 * ★ Личность видна и СОСЕДНИМ гостевым процессам.
 *
 * Зигота решает, что вправе делать проситель, по SO_PEERCRED — то есть по
 * НАСТОЯЩИМ правам соединившегося процесса, как их видит ядро хозяина. У нас
 * это uid приложения, а не 1000, и первый же запуск приложения обрывается:
 *
 *   E Zygote   Zygote security policy prevents request:
 *   E Zygote   ZygoteSecurityException: App UIDs may not specify uid's or gid's
 *                 at ZygoteConnection.applyUidSecurityPolicy(ZygoteConnection.java:552)
 *   E Process  Starting VM process through Zygote failed
 *   E ActivityManager  Failure starting process com.android.systemui
 *
 * Врать «всегда root» нельзя: это молча выключило бы ВСЕ проверки прав
 * просителя внутри гостя, а такие тихие подмены потом стоят часов. Поэтому
 * каждый процесс qemu выкладывает свою личность в файл, названный его
 * ХОЗЯЙСКИМ номером процесса, — а номер в SO_PEERCRED ядро отдаёт настоящий,
 * и он указывает ровно на тот же процесс qemu. Получается точный ответ без
 * всякого общего состояния и без рукопожатий в потоке данных.
 *
 * Каталог задаётся переменной GUEST_CREDS. Нет её — возможность выключена и
 * SO_PEERCRED идёт как есть.
 */
static void creds_publish_locked(void)
{
    const char *dir = getenv("GUEST_CREDS");
    char path[PATH_MAX], tmp[PATH_MAX];
    char buf[64];
    int fd, n;

    if (!dir || !*dir) {
        return;
    }
    if (snprintf(path, sizeof path, "%s/%d", dir, (int)getpid()) >= (int)sizeof path ||
        snprintf(tmp, sizeof tmp, "%s/.%d.tmp", dir, (int)getpid()) >= (int)sizeof tmp) {
        return;
    }
    /*
     * ⚠️ 先寫暫存檔再 rename 換上：檔案隨時被鄰居讀，O_TRUNC 直寫會讓讀者
     * 看到空檔／半截（peercred 退回宿主 uid，見 guest_ids_child_env 的
     * dhcp.* 案例），短寫還會留下舊身分的尾巴。rename 同目錄原子換檔，
     * 讀者只會看到完整的舊檔或新檔。
     */
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return;
    }
    n = snprintf(buf, sizeof buf, "%d %d\n", (int)C.euid, (int)C.egid);
    if (write(fd, buf, n) != n) {
        close(fd);
        unlink(tmp);
        return;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) {
        /* Молча: это вспомогательные сведения, а не работа гостя. */
        unlink(tmp);
    }
}

int guest_ids_peercred(int pid, int *uid, int *gid)
{
    const char *dir = getenv("GUEST_CREDS");
    char path[PATH_MAX];
    char buf[64];
    int fd, n, u = -1, g = -1;

    if (!dir || !*dir || pid <= 0) {
        return 0;
    }
    if (snprintf(path, sizeof path, "%s/%d", dir, pid) >= (int)sizeof path) {
        return 0;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = 0;
    if (sscanf(buf, "%d %d", &u, &g) != 2 || u < 0 || g < 0) {
        return 0;
    }
    *uid = u;
    *gid = g;
    return 1;
}

/*
 * ⚠️ Захват без ветвления на «уже готово»: ids_init вызывается из каждой точки
 * входа, а первый вызов приходит из однопоточного пролога (getuid в линкере),
 * задолго до появления гостевых потоков.
 */
#define ENTER() do { ids_init(); qemu_mutex_lock(&lock); } while (0)
/* ⚠️ Выкладываем ПОД замком: иначе сосед прочтёт полуправку. */
#define LEAVE() do { creds_publish_locked(); qemu_mutex_unlock(&lock); } while (0)

/*
 * ★ Личность для ДОЧЕРНЕГО процесса при execve (режим «init прошивки», патч 0079).
 * Строки окружения кладутся в out (по GUEST_IDS_ENV_LEN байт каждая); возвращает
 * их число. Права ребёнок выводит сам: у root полный набор, у прочих — ambient,
 * как после execve обычного файла.
 */
int guest_ids_child_env(const char *guest_path, char out[][GUEST_IDS_ENV_LEN], int max)
{
    char groups[GUEST_IDS_ENV_LEN - 14];
    size_t off = 0;
    int i, n = 0;

    if (max < GUEST_IDS_ENV_N) {
        return 0;
    }
    /*
     * ★ execve 前先把身分按「本 pid」發布出去（creds_publish_locked）。
     * fork 出來的子行程 pid 是新的，GUEST_CREDS 裡沒有它的檔案；execve 後
     * 新 qemu 的 ids_init 是懶觸發的，短命程式可能從未呼叫 getuid 就先連上
     * 鄰居——4.4 的 rb-dhcp.sh 就是這樣：sh fork+exec 的 setprop 直接連
     * property_service，init 的 SO_PEERCRED 查不到檔案、退回宿主 app uid
     * （真機 12778），dhcp.wlan0.* 八屬性被 check_perms 全拒（只放行
     * uid 0／AID_SYSTEM／AID_DHCP），NetUtils 等不到 result 逾時。
     * execve 不換 pid，此刻發布的身分正是新程式的身分（與下面送出的
     * GUEST_EUID/GUEST_EGID 同一份模型）。發布走 rename 原子換檔，
     * 鄰居同時讀也不會看到空檔，所以舊的「怕讀到半截而不發布」不再成立。
     * ENTER()/LEAVE() 仍不用：LEAVE 會在每次 execve 重複發布同一份，
     * 這裡持鎖發布一次即可。
     */
    ids_init();
    qemu_mutex_lock(&lock);
    creds_publish_locked();
    groups[0] = '\0';
    for (i = 0; i < C.ngroups; i++) {
        int w = snprintf(groups + off, sizeof groups - off, "%s%u",
                         i ? "," : "", (unsigned)C.groups[i]);

        if (w < 0 || (size_t)w >= sizeof groups - off) {
            groups[off] = '\0';     /* не влезло — берём сколько влезло */
            break;
        }
        off += (size_t)w;
    }
    snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_UID=%u", (unsigned)C.ruid);
    snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_EUID=%u", (unsigned)C.euid);
    snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_GID=%u", (unsigned)C.rgid);
    snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_EGID=%u", (unsigned)C.egid);
    snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_GROUPS=%s", groups);
    /* ★ Ambient 與 inheritable 也要穿過 execve（核心兩者都保留，ambient 在
     * 非特權檔案上還會套用到 permitted/effective）。 */
    {
        /*
         * ★ EXECVE-ПРЕОБРАЗОВАНИЕ ПРАВ (cap_bprm_set_creds, ядро 4.4):
         *   fP=(X & file_perm) | (inh & file_inh)   — файловые права бинаря
         *   root (ruid==0 или euid==0): permitted = X | inh, effective при euid==0
         *   ambient сбрасывается при file caps или setid-exec
         *   permitted |= ambient; effective = fE ? permitted : ambient
         * Раньше здесь всегда было «perm=eff=ambient» — из-за этого logd
         * (права файлом, не .rc) умирал на первом же capset: permitted пуст,
         * drop_privs получает EPERM и выходит с 255, /dev/log мёртв.
         */
        const FCap *fc = fcap_lookup(guest_path);
        int has_cap = fc != NULL;
        int is_setid = (C.euid != C.ruid || C.egid != C.rgid);
        int is_root = (C.ruid == 0 || C.euid == 0);
        int eff_flag = 0;
        uint32_t nperm[2] = { 0, 0 }, neff[2] = { 0, 0 }, namb[2] = { C.amb[0], C.amb[1] };

        if (has_cap || is_setid) {
            namb[0] = namb[1] = 0;
        }
        if (!(C.securebits & SECBIT_NOROOT)) {
            if (has_cap && C.ruid != 0 && C.euid == 0) {
                /* suid-root бинарь с файловыми правами: ядро пропускает root-правило */
                nperm[0] = (C.bset[0] & fc->perm[0]) | (C.inh[0] & fc->inh[0]);
                nperm[1] = (C.bset[1] & fc->perm[1]) | (C.inh[1] & fc->inh[1]);
                eff_flag = fc->eff;
            } else if (is_root) {
                nperm[0] = C.bset[0] | C.inh[0];
                nperm[1] = C.bset[1] | C.inh[1];
                eff_flag = (C.euid == 0);
            } else if (has_cap) {
                nperm[0] = (C.bset[0] & fc->perm[0]) | (C.inh[0] & fc->inh[0]);
                nperm[1] = (C.bset[1] & fc->perm[1]) | (C.inh[1] & fc->inh[1]);
                eff_flag = fc->eff;
            }
        } else if (has_cap) {
            nperm[0] = (C.bset[0] & fc->perm[0]) | (C.inh[0] & fc->inh[0]);
            nperm[1] = (C.bset[1] & fc->perm[1]) | (C.inh[1] & fc->inh[1]);
            eff_flag = fc->eff;
        }
        nperm[0] |= namb[0];
        nperm[1] |= namb[1];
        namb[0] &= nperm[0] & C.inh[0];
        namb[1] &= nperm[1] & C.inh[1];
        if (eff_flag) {
            neff[0] = nperm[0];
            neff[1] = nperm[1];
        } else {
            neff[0] = namb[0];
            neff[1] = namb[1];
        }
        snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_AMB=%u,%u", namb[0], namb[1]);
        snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_INH=%u,%u", C.inh[0], C.inh[1]);
        snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_PERM=%u,%u", nperm[0], nperm[1]);
        snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_EFF=%u,%u", neff[0], neff[1]);
        snprintf(out[n++], GUEST_IDS_ENV_LEN, "GUEST_BSET=%u,%u", C.bset[0], C.bset[1]);
    }
    qemu_mutex_unlock(&lock);
    return n;
}

/* Эта строка окружения — из тех, что задаёт guest_ids_child_env? */
bool guest_ids_is_child_env(const char *e)
{
    static const char *const names[] = {
        "GUEST_UID=", "GUEST_EUID=", "GUEST_GID=", "GUEST_EGID=",
        "GUEST_GROUPS=", "GUEST_AMB=", "GUEST_INH=", "GUEST_PERM=",
        "GUEST_EFF=", "GUEST_BSET=", "GUEST_FILECAPS=",
    };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(names); i++) {
        if (strncmp(e, names[i], strlen(names[i])) == 0) {
            return true;
        }
    }
    return false;
}

int guest_ids_getuid(void)  { ids_init(); return C.ruid; }
int guest_ids_geteuid(void) { ids_init(); return C.euid; }
int guest_ids_getsuid(void) { ids_init(); return C.suid; }
int guest_ids_getfsuid(void){ ids_init(); return C.fsuid; }
int guest_ids_getgid(void)  { ids_init(); return C.rgid; }
int guest_ids_getegid(void) { ids_init(); return C.egid; }
int guest_ids_getsgid(void) { ids_init(); return C.sgid; }
int guest_ids_getfsgid(void){ ids_init(); return C.fsgid; }

/* Всемогущ ли гость сейчас. Проверяется до правки, как и в ядре. */
static bool privileged(void)
{
    return C.euid == 0;
}

/*
 * ★★★★★ ПРАВА, А НЕ ТОЛЬКО НУЛЕВОЙ UID.
 *
 * ⚠️ Из-за этого В СТЕНДЕ НЕ УСТАНАВЛИВАЛОСЬ НИ ОДНО ПРИЛОЖЕНИЕ, и выглядело
 * это как беда установщика, а не наша. В журнале было ровно одно внятное слово:
 *
 *     I PackageManager  Running dexopt on: com.vendor.game
 *     E installd        setgid(50190) failed in installd during dexopt
 *     W installd        DexInv: --- END '/data/app/….apk' --- status=0x4000
 *
 * Разгадка в том, как устроен сам installd. Он стартует под root, но сразу
 * ПОНИЖАЕТ себе личность до AID_INSTALL (1012) — и делает это аккуратно:
 * `prctl(PR_SET_KEEPCAPS, 1)`, `setgid(1012)`, `setuid(1012)`, а следом
 * `capset`, которым оставляет себе ровно пять прав: CAP_DAC_OVERRIDE,
 * CAP_CHOWN, CAP_FOWNER, CAP_SETUID и CAP_SETGID. Двумя последними он потом и
 * работает: перед dexopt ветвится и в потомке зовёт setgid/setuid на личность
 * приложения. В ядре это проходит по праву, а не по нулевому uid.
 *
 * Наша модель смотрела только `euid == 0`. Пока процесс был root, всё
 * сходилось; как только installd честно понизился — любая смена личности
 * стала отвечать отказом, dexopt выходил с кодом 64, и установка обрывалась.
 *
 * Теперь спрашиваем ДЕЙСТВУЮЩИЙ набор прав, как ядро. Права модель и так
 * ведёт (capget/capset), не хватало только этой проверки.
 */
#define GUEST_CAP_SETGID 6
#define GUEST_CAP_SETUID 7
#define GUEST_CAP_SETPCAP 8

static bool has_cap(int cap)
{
    return (C.eff[cap >> 5] & (1u << (cap & 31))) != 0;
}

static bool may_setuid(void) { return privileged() || has_cap(GUEST_CAP_SETUID); }
static bool may_setgid(void) { return privileged() || has_cap(GUEST_CAP_SETGID); }

int guest_ids_setuid(uid_t uid)
{
    int r = 0;

    ENTER();
    if (may_setuid()) {
        /*
         * ★ Ровно та тонкость, ради которой зигота и зовёт PR_SET_KEEPCAPS:
         * при setuid из root ядро сбрасывает права, ЕСЛИ keepcaps не выставлен.
         * Воспроизводим это, иначе система, положившаяся на сохранение прав,
         * увидит у себя не то, что ожидала.
         */
        /*
         * ⚠️ Права сбрасываются при ПЕРЕХОДЕ ИЗ ROOT, а не при любой смене
         * личности. Раньше здесь стояло просто «uid != 0», и это было
         * безобидно только потому, что менять личность мог один лишь root.
         * Теперь это может и обладатель CAP_SETUID (тот же installd под
         * AID_INSTALL), и для него сброс был бы неверен: в ядре процесс,
         * который уже не root, своих прав такой сменой не теряет.
         */
        int was_root = (C.euid == 0);

        C.ruid = C.euid = C.suid = C.fsuid = uid;
        if (was_root && uid != 0) {
            if (!keepcaps_now()) {
                C.perm[0] = C.perm[1] = 0;
            }
            C.eff[0] = C.eff[1] = 0;
        }
    } else if (uid == C.ruid || uid == C.suid) {
        C.euid = C.fsuid = uid;
    } else {
        r = -EPERM;
    }
    LEAVE();
    return r;
}

int guest_ids_setgid(gid_t gid)
{
    int r = 0;

    ENTER();
    if (may_setgid()) {
        C.rgid = C.egid = C.sgid = C.fsgid = gid;
    } else if (gid == C.rgid || gid == C.sgid) {
        C.egid = C.fsgid = gid;
    } else {
        r = -EPERM;
    }
    LEAVE();
    return r;
}

int guest_ids_setreuid(uid_t ruid, uid_t euid)
{
    int r = 0;

    ENTER();
    if (!may_setuid() &&
        ((ruid != (uid_t)-1 && ruid != C.ruid && ruid != C.euid) ||
         (euid != (uid_t)-1 && euid != C.ruid && euid != C.euid &&
          euid != C.suid))) {
        r = -EPERM;
    } else {
        if (ruid != (uid_t)-1) {
            C.ruid = ruid;
        }
        if (euid != (uid_t)-1) {
            C.euid = C.fsuid = euid;
        }
        if (ruid != (uid_t)-1 || (euid != (uid_t)-1 && euid != C.ruid)) {
            C.suid = C.euid;
        }
    }
    LEAVE();
    return r;
}

int guest_ids_setregid(gid_t rgid, gid_t egid)
{
    int r = 0;

    ENTER();
    if (!may_setgid() &&
        ((rgid != (gid_t)-1 && rgid != C.rgid && rgid != C.egid) ||
         (egid != (gid_t)-1 && egid != C.rgid && egid != C.egid &&
          egid != C.sgid))) {
        r = -EPERM;
    } else {
        if (rgid != (gid_t)-1) {
            C.rgid = rgid;
        }
        if (egid != (gid_t)-1) {
            C.egid = C.fsgid = egid;
        }
        if (rgid != (gid_t)-1 || (egid != (gid_t)-1 && egid != C.rgid)) {
            C.sgid = C.egid;
        }
    }
    LEAVE();
    return r;
}

int guest_ids_setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
    int r = 0;

    ENTER();
    if (!may_setuid()) {
        uid_t want[3] = { ruid, euid, suid };
        int i;

        for (i = 0; i < 3; i++) {
            if (want[i] != (uid_t)-1 && want[i] != C.ruid &&
                want[i] != C.euid && want[i] != C.suid) {
                r = -EPERM;
                break;
            }
        }
    }
    if (r == 0) {
        if (ruid != (uid_t)-1) {
            C.ruid = ruid;
        }
        if (euid != (uid_t)-1) {
            C.euid = C.fsuid = euid;
        }
        if (suid != (uid_t)-1) {
            C.suid = suid;
        }
    }
    LEAVE();
    return r;
}

int guest_ids_setresgid(gid_t rgid, gid_t egid, gid_t sgid)
{
    int r = 0;

    ENTER();
    if (!may_setgid()) {
        gid_t want[3] = { rgid, egid, sgid };
        int i;

        for (i = 0; i < 3; i++) {
            if (want[i] != (gid_t)-1 && want[i] != C.rgid &&
                want[i] != C.egid && want[i] != C.sgid) {
                r = -EPERM;
                break;
            }
        }
    }
    if (r == 0) {
        if (rgid != (gid_t)-1) {
            C.rgid = rgid;
        }
        if (egid != (gid_t)-1) {
            C.egid = C.fsgid = egid;
        }
        if (sgid != (gid_t)-1) {
            C.sgid = sgid;
        }
    }
    LEAVE();
    return r;
}

int guest_ids_setfsuid(uid_t fsuid)
{
    int old;

    ENTER();
    old = C.fsuid;
    if (may_setuid() || fsuid == C.ruid || fsuid == C.euid ||
        fsuid == C.suid || fsuid == C.fsuid) {
        C.fsuid = fsuid;
    }
    LEAVE();
    return old;               /* ядро всегда отдаёт прежнее, отказа нет */
}

int guest_ids_setfsgid(gid_t fsgid)
{
    int old;

    ENTER();
    old = C.fsgid;
    if (may_setgid() || fsgid == C.rgid || fsgid == C.egid ||
        fsgid == C.sgid || fsgid == C.fsgid) {
        C.fsgid = fsgid;
    }
    LEAVE();
    return old;
}

int guest_ids_getgroups(int size, gid_t *list)
{
    int n;

    ENTER();
    n = C.ngroups;
    if (size == 0) {
        LEAVE();
        return n;             /* «сколько их» — размер буфера не нужен */
    }
    if (size < n) {
        LEAVE();
        return -EINVAL;
    }
    memcpy(list, C.groups, (size_t)n * sizeof(gid_t));
    LEAVE();
    return n;
}

int guest_ids_setgroups(int size, const gid_t *list)
{
    ENTER();
    if (size < 0 || size > GUEST_NGROUPS) {
        LEAVE();
        return -EINVAL;
    }
    if (!may_setgid()) {
        LEAVE();
        return -EPERM;
    }
    if (size > 0) {
        memcpy(C.groups, list, (size_t)size * sizeof(gid_t));
    }
    C.ngroups = size;
    LEAVE();
    return 0;
}

/*
 * Смена владельца файла: хозяин отказывает, гость обязан считать, что вышло.
 *
 * installd прошивки заводит каталог пакета так:
 *
 *   mkdir(pkgdir, 0751); chmod(pkgdir, 0751); chown(pkgdir, uid, gid);
 *
 * и на отказе ЛЮБОГО шага делает unlink(pkgdir) и возвращает ошибку. Мы не
 * root, chown отдаёт EPERM — и каталоги данных всех пакетов прошивки исчезали
 * сразу после создания:
 *
 *   E installd        cannot chown dir '/data/data/com.android.settings': Operation not permitted
 *   W PackageManager  Unable to create data directory: /data/data/com.vendor.app
 *   E ActivityThread  Failed to find provider info for settings
 *
 * а без провайдера настроек system_server умирает в PowerManagerService.
 *
 * ⚠️ Настоящий владелец у файлов остаётся хозяйский (uid приложения). Гостю мы
 * пока не показываем то, что он «поставил»: stat отдаёт правду. Там, где
 * система СВЕРЯЕТ владельца (PackageManagerService сверяет владельца каталога
 * данных с uid пакета), это будет видно — и лечиться отдельно.
 */
int guest_ids_chown_forgive(int host_errno, const char *what)
{
    static bool told;

    if (host_errno != EPERM && host_errno != EACCES) {
        return 0;
    }
    if (!told) {
        told = true;
        qemu_log_mask(LOG_UNIMP,
                      "guest_ids: смену владельца хозяин не даёт (%s) — "
                      "гостю отвечаем успехом\n", what ? what : "?");
    }
    return 1;
}

/* Сколько слоёв прав в наборе: версия 1 — один, версии 2 и 3 — два. */
static int cap_items(uint32_t version)
{
    return version == _LINUX_CAPABILITY_VERSION_1 ? 1 : 2;
}

int guest_ids_capget(struct __user_cap_header_struct *hdr,
                   struct __user_cap_data_struct *data)
{
    int i, n;

    ENTER();
    /*
     * ⚠️ Ядро на неизвестной версии ПЕРЕЗАПИСЫВАЕТ поле version той, что
     * поддерживает, и возвращает EINVAL. Гость на это рассчитывает: bionic
     * пробует версию, читает ответ и повторяет. Ведём себя так же.
     */
    if (hdr->version != _LINUX_CAPABILITY_VERSION_1 &&
        hdr->version != _LINUX_CAPABILITY_VERSION_2 &&
        hdr->version != _LINUX_CAPABILITY_VERSION_3) {
        hdr->version = _LINUX_CAPABILITY_VERSION_3;
        LEAVE();
        return -EINVAL;
    }
    if (hdr->pid != 0 && hdr->pid != (int)getpid()) {
        LEAVE();
        return -ESRCH;        /* чужие процессы у нас не заведены */
    }
    if (data) {
        n = cap_items(hdr->version);
        for (i = 0; i < n; i++) {
            data[i].effective = C.eff[i];
            data[i].permitted = C.perm[i];
            data[i].inheritable = C.inh[i];
        }
    }
    LEAVE();
    return 0;
}

int guest_ids_capset(struct __user_cap_header_struct *hdr,
                   const struct __user_cap_data_struct *data)
{
    int i, n;

    ENTER();
    if (hdr->version != _LINUX_CAPABILITY_VERSION_1 &&
        hdr->version != _LINUX_CAPABILITY_VERSION_2 &&
        hdr->version != _LINUX_CAPABILITY_VERSION_3) {
        hdr->version = _LINUX_CAPABILITY_VERSION_3;
        LEAVE();
        return -EINVAL;
    }
    if (hdr->pid != 0 && hdr->pid != (int)getpid()) {
        LEAVE();
        return -EPERM;        /* менять права чужому нельзя и в ядре */
    }
    if (!data) {
        LEAVE();
        return -EFAULT;
    }
    n = cap_items(hdr->version);
    for (i = 0; i < n; i++) {
        /*
         * Ядро требует, чтобы новый набор не выходил за прежний permitted.
         * Проверку повторяем: система на неё опирается — zygote ставит
         * system_server'у урезанный набор и ждёт, что он именно урежется.
         */
        if ((data[i].permitted & ~C.perm[i]) ||
            (data[i].effective & ~data[i].permitted)) {
            LEAVE();
            return -EPERM;
        }
    }
    for (i = 0; i < n; i++) {
        C.eff[i] = data[i].effective;
        C.perm[i] = data[i].permitted;
        C.inh[i] = data[i].inheritable;
    }
    for (i = 0; i < n; i++) {
        /* Ядро сбрасывает ambient-биты, которых больше нет в permitted ∩ inheritable. */
        C.amb[i] &= C.perm[i] & C.inh[i];
    }
    if (n == 1) {
        C.eff[1] = C.perm[1] = C.inh[1] = C.amb[1] = 0;
    }
    LEAVE();
    return 0;
}

#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#define PR_CAP_AMBIENT_IS_SET 1
#define PR_CAP_AMBIENT_RAISE 2
#define PR_CAP_AMBIENT_LOWER 3
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif

int guest_ids_prctl(int option, unsigned long a2, unsigned long a3,
                  unsigned long a4, unsigned long a5, long *out)
{
    (void)a3; (void)a4; (void)a5;

    switch (option) {
    case PR_SET_KEEPCAPS:
        /*
         * ★ Тот самый вызов, на котором умирал system_server. У хозяина он
         * отдаёт EPERM: зигота Android запирает securebits процессам
         * приложений. Здесь он просто взводит флаг в НАШЕЙ модели.
         */
        ENTER();
        if (a2 != 0 && a2 != 1) {
            LEAVE();
            *out = -EINVAL;
            return 1;
        }
        C.keepcaps = (int)a2;
        if (C.keepcaps) {
            C.securebits |= SECBIT_KEEP_CAPS;
        } else {
            C.securebits &= ~SECBIT_KEEP_CAPS;
        }
        LEAVE();
        *out = 0;
        return 1;

    case PR_GET_KEEPCAPS:
        ENTER();
        *out = C.keepcaps;
        LEAVE();
        return 1;

    case PR_SET_SECUREBITS:
        ENTER();
        if (!privileged()) {
            LEAVE();
            *out = -EPERM;
            return 1;
        }
        C.securebits = (uint32_t)a2;
        if (C.securebits & SECBIT_KEEP_CAPS) {
            /* init 8.0 держит права через securebits, а не PR_SET_KEEPCAPS:
             * SetProcessAttributes ставит SECBIT_KEEP_CAPS перед setuid. */
            C.keepcaps = 1;
        }
        LEAVE();
        *out = 0;
        return 1;

    case PR_GET_SECUREBITS:
        ENTER();
        *out = C.securebits;
        LEAVE();
        return 1;

    case PR_CAP_AMBIENT:
        /* prctl(PR_CAP_AMBIENT, subcommand, cap)：a2 是子命令、a3 才是
         * capability 編號。先前兩者寫反，init 8.0 替服務 raise ambient
         * （logd 的 SYSLOG/AUDIT_CONTROL/SETGID 等 rc capabilities）一律
         * 吃 EINVAL，服務 exec 後 permitted 為空，logd 在 drop_privs 的
         * capset 死 255、logcat 全空（2026-12-26 真機診斷）。 */
        ENTER();
        if (a2 == PR_CAP_AMBIENT_CLEAR_ALL) {
            C.amb[0] = C.amb[1] = 0;
            *out = 0;
        } else if (a3 > 63) {
            *out = -EINVAL;
        } else if (a2 == PR_CAP_AMBIENT_RAISE) {
            /* Поднять можно только бит из permitted ∩ inheritable (как в ядре). */
            uint32_t m = 1u << (a3 & 31);
            if ((C.perm[a3 >> 5] & m) && (C.inh[a3 >> 5] & m)) {
                C.amb[a3 >> 5] |= m;
                *out = 0;
            } else {
                *out = -EPERM;
            }
        } else if (a2 == PR_CAP_AMBIENT_LOWER) {
            C.amb[a3 >> 5] &= ~(1u << (a3 & 31));
            *out = 0;
        } else if (a2 == PR_CAP_AMBIENT_IS_SET) {
            *out = (C.amb[a3 >> 5] >> (a3 & 31)) & 1u;
        } else {
            *out = -EINVAL;
        }
        LEAVE();
        return 1;

    case PR_CAPBSET_READ:
        ENTER();
        if (a2 > 63) {
            *out = -EINVAL;
        } else {
            *out = (C.bset[a2 >> 5] >> (a2 & 31)) & 1u;
        }
        LEAVE();
        return 1;

    case PR_CAPBSET_DROP:
        ENTER();
        if (a2 > 63) {
            *out = -EINVAL;
        } else if (privileged() || has_cap(GUEST_CAP_SETPCAP)) {
            C.bset[a2 >> 5] &= ~(1u << (a2 & 31));
            *out = 0;
        } else {
            *out = -EPERM;
        }
        LEAVE();
        return 1;

    default:
        return 0;             /* не про личность — пусть идёт своим путём */
    }
}
