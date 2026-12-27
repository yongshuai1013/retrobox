/* RetroBox 假 sensors HAL（Donut 世代 control/data 雙裝置形狀）。
 *
 * HTC Tattoo 1.6：原廠 sensors.bahamas.so 被 keep-hal 清掉，
 * SensorService 載不到模組、system_server signal 11 重拉。
 * 第一版誤用 Gingerbread 的 sensors_poll_device_t{activate,
 * setDelay,poll}，Donut 根本沒有 poll device：control 裝置是
 * open_data_source/activate/set_delay/wake，data 裝置是
 * data_open/data_close/poll，函式指標錯位一格以上——
 * activate 收到垃圾參數、wake() 跳去執行 enabled 的值，
 * 方向未指定的 App（簡訊/瀏覽器）退出停用感測器就崩
 * （diag 20261227-1857/1900，rb-sensors.log 垃圾值逐格對上）。
 *
 * 本版照 Donut sensors.h + goldfish 2009 實作形狀：
 * - sensor_t 無 minDelay，reserved[9] 全零，handle=0。
 * - control 住 system_server，open_data_source 建 socketpair，
 *   一端回傳 fd（經 ParcelFileDescriptor 跨行程給 app），
 *   activate/set_delay/wake 以小訊息廣播給所有 data 端。
 * - data 住 app，data_open(fd) 後 poll：select 以 delay 為
 *   逾時，enabled 時回靜止加速度事件（回傳 handle=0，
 *   data.sensor=1<<handle），收到 wake 回 0x7FFFFFFF。
 * 一顆靜止加速度計（z=9.81），不假裝有真硬體。
 * 只用舊 bionic 有的符號，symbol gate 會擋新符號。
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <errno.h>

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_t *methods;
    void *dso;
    uint32_t reserved[32 - 7];
} hw_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    hw_module_t *module;
    uint32_t reserved[12];
    int (*close)(struct hw_device_t *device);
} hw_device_t;

typedef struct sensor_t {
    const char *name;
    const char *vendor;
    int version;
    int handle;
    int type;
    float maxRange;
    float resolution;
    float power;
    void *reserved[9];
} sensor_t;

typedef struct sensors_data_t {
    int sensor;
    union {
        float v[3];
        struct { float x, y, z; };
        struct { float temperature; };
        struct { float distance; };
        struct { float light; };
    };
    int8_t status;
    uint8_t reserved[3];
    int64_t time;
    uint32_t reserved2[4];
} sensors_data_t;

struct sensors_control_device_t;
typedef struct sensors_control_device_t {
    hw_device_t common;
    int (*open_data_source)(struct sensors_control_device_t *dev);
    int (*activate)(struct sensors_control_device_t *dev, int handle,
                    int enabled);
    int (*set_delay)(struct sensors_control_device_t *dev, int32_t ms);
    int (*wake)(struct sensors_control_device_t *dev);
} sensors_control_device_t;

struct sensors_data_device_t;
typedef struct sensors_data_device_t {
    hw_device_t common;
    int (*data_open)(struct sensors_data_device_t *dev, int fd);
    int (*data_close)(struct sensors_data_device_t *dev);
    int (*poll)(struct sensors_data_device_t *dev, sensors_data_t *data);
} sensors_data_device_t;

typedef struct sensors_module_t {
    hw_module_t common;
    int (*get_sensors_list)(struct sensors_module_t *module,
                            sensor_t const **list);
} sensors_module_t;

#define SENSOR_TYPE_ACCELEROMETER 1
#define ID_ACCELEROMETER 0
#define SENSORS_HANDLE_WAKE 0x7FFFFFFF

static int rb_log_count;
static void rb_log(const char *what, int a, long long b)
{
    char buf[128];
    int n, fd;
    if (rb_log_count >= 64) return;
    rb_log_count++;
    n = snprintf(buf, sizeof buf, "sensors %s a=%d b=%lld\n", what, a, b);
    if (n <= 0) return;
    fd = open("/data/rb-sensors.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    (void)write(fd, buf, (size_t)n);
    close(fd);
}

static const sensor_t rb_sensors[] = {
    {
        .name = "RetroBox Accelerometer",
        .vendor = "RetroBox",
        .version = 1,
        .handle = ID_ACCELEROMETER,
        .type = SENSOR_TYPE_ACCELEROMETER,
        .maxRange = 39.24f,
        .resolution = 0.01f,
        .power = 0.5f,
        .reserved = { 0 },
    },
};

static int rb_get_sensors_list(sensors_module_t *module,
                               sensor_t const **list)
{
    (void)module;
    *list = rb_sensors;
    return (int)(sizeof(rb_sensors) / sizeof(rb_sensors[0]));
}

/* control -> data 訊息：'E' enabled(int) / 'D' delay_ms(int) / 'W' wake */
struct rb_msg { char kind; int value; };

#define RB_MAX_DATA 16
static int rb_data_fds[RB_MAX_DATA];
static int rb_enabled;
static int rb_delay_ms = 200;

static void rb_broadcast(char kind, int value)
{
    struct rb_msg m;
    int i;
    m.kind = kind; m.value = value;
    for (i = 0; i < RB_MAX_DATA; i++) {
        if (rb_data_fds[i] > 0) {
            if (write(rb_data_fds[i], &m, sizeof m) < 0) {
                close(rb_data_fds[i]);
                rb_data_fds[i] = 0;
            }
        }
    }
}

typedef struct rb_control_device {
    sensors_control_device_t dev;
} rb_control_device;

static int rb_open_data_source(sensors_control_device_t *dev)
{
    int sv[2], i;
    (void)dev;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -errno;
    for (i = 0; i < RB_MAX_DATA; i++) {
        if (rb_data_fds[i] == 0) { rb_data_fds[i] = sv[0]; break; }
    }
    if (i == RB_MAX_DATA) { close(sv[0]); close(sv[1]); return -24; }
    /* 先送當前狀態快照，app 後開不漏 enabled/delay。 */
    {
        struct rb_msg m;
        m.kind = 'E'; m.value = rb_enabled;
        (void)write(sv[0], &m, sizeof m);
        m.kind = 'D'; m.value = rb_delay_ms;
        (void)write(sv[0], &m, sizeof m);
    }
    rb_log("open_data_source", sv[1], rb_enabled);
    return sv[1];
}

static int rb_activate(sensors_control_device_t *dev, int handle, int enabled)
{
    (void)dev;
    rb_log("activate", handle, enabled);
    rb_enabled = enabled ? 1 : 0;
    rb_broadcast('E', rb_enabled);
    return 0;
}

static int rb_set_delay(sensors_control_device_t *dev, int32_t ms)
{
    (void)dev;
    rb_log("set_delay", (int)ms, 0);
    if (ms < 10) ms = 10;
    if (ms > 1000) ms = 1000;
    rb_delay_ms = ms;
    rb_broadcast('D', ms);
    return 0;
}

static int rb_wake(sensors_control_device_t *dev)
{
    (void)dev;
    rb_log("wake", 0, 0);
    rb_broadcast('W', 0);
    return 0;
}

typedef struct rb_data_device {
    sensors_data_device_t dev;
    int fd;
    int enabled;
    int delay_ms;
} rb_data_device;

static int rb_data_open(sensors_data_device_t *dev, int fd)
{
    rb_data_device *d = (rb_data_device *)dev;
    rb_log("data_open", fd, 0);
    d->fd = fd;
    return 0;
}

static int rb_data_close(sensors_data_device_t *dev)
{
    rb_data_device *d = (rb_data_device *)dev;
    if (d->fd >= 0) close(d->fd);
    d->fd = -1;
    return 0;
}

static int rb_poll(sensors_data_device_t *dev, sensors_data_t *data)
{
    rb_data_device *d = (rb_data_device *)dev;
    struct timespec ts;
    if (!d || !data) return -22;
    for (;;) {
        fd_set rf;
        struct timeval tv;
        int delay = d->delay_ms > 0 ? d->delay_ms : 200;
        int maxfd = d->fd;
        int r;
        FD_ZERO(&rf);
        if (d->fd >= 0) FD_SET(d->fd, &rf);
        tv.tv_sec = delay / 1000;
        tv.tv_usec = (delay % 1000) * 1000;
        r = select(maxfd + 1, d->fd >= 0 ? &rf : NULL, NULL, NULL, &tv);
        if (r > 0 && d->fd >= 0 && FD_ISSET(d->fd, &rf)) {
            struct rb_msg m;
            ssize_t n = read(d->fd, &m, sizeof m);
            if (n == (ssize_t)sizeof m) {
                if (m.kind == 'E') d->enabled = m.value;
                else if (m.kind == 'D') d->delay_ms = m.value;
                else if (m.kind == 'W') return SENSORS_HANDLE_WAKE;
                continue;
            }
            if (n <= 0) { /* control 端關了，阻塞避免空轉 */
                ts.tv_sec = 1; ts.tv_nsec = 0;
                nanosleep(&ts, NULL);
                continue;
            }
            continue;
        }
        if (r == 0 && d->enabled) break; /* 逾時且啟用：回一筆事件 */
        if (r < 0 && errno != EINTR) {
            ts.tv_sec = 0; ts.tv_nsec = 10000000L;
            nanosleep(&ts, NULL);
        }
    }
    memset(data, 0, sizeof(*data));
    data->sensor = 1 << ID_ACCELEROMETER;
    data->x = 0.0f;
    data->y = 0.0f;
    data->z = 9.81f;
    data->status = 3;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    data->time = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    return ID_ACCELEROMETER;
}

static int rb_close(hw_device_t *device)
{
    free(device);
    return 0;
}

static int rb_open(const hw_module_t *module, const char *id,
                   hw_device_t **device)
{
    rb_log("open", id ? (int)id[0] : -1, 0);
    if (id && strcmp(id, "control") == 0) {
        rb_control_device *d = calloc(1, sizeof(*d));
        if (!d) return -12;
        d->dev.common.tag = 0x48574454;
        d->dev.common.module = (hw_module_t *)module;
        d->dev.common.close = rb_close;
        d->dev.open_data_source = rb_open_data_source;
        d->dev.activate = rb_activate;
        d->dev.set_delay = rb_set_delay;
        d->dev.wake = rb_wake;
        *device = &d->dev.common;
        return 0;
    }
    if (id && strcmp(id, "data") == 0) {
        rb_data_device *d = calloc(1, sizeof(*d));
        if (!d) return -12;
        d->dev.common.tag = 0x48574454;
        d->dev.common.module = (hw_module_t *)module;
        d->dev.common.close = rb_close;
        d->dev.data_open = rb_data_open;
        d->dev.data_close = rb_data_close;
        d->dev.poll = rb_poll;
        d->fd = -1;
        d->delay_ms = 200;
        *device = &d->dev.common;
        return 0;
    }
    return -22;
}

static hw_module_methods_t rb_methods = { .open = rb_open };

__attribute__((visibility("default"))) sensors_module_t HMI = {
    .common = {
        .tag = 0x48574d54,
        .module_api_version = 0,
        .hal_api_version = 0,
        .id = "sensors",
        .name = "RetroBox Sensors",
        .author = "RetroBox",
        .methods = &rb_methods,
    },
    .get_sensors_list = rb_get_sensors_list,
};
