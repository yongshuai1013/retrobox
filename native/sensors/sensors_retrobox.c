/* RetroBox 假 sensors HAL（Donut 世代 sensors.h 形狀）。
 *
 * HTC Tattoo 1.6：原廠 sensors.bahamas.so 被 common 的 keep-hal 清掉
 * （只留 gralloc/keystore），SensorService 載不到任何 sensors 模組、
 * SensorManager found sensor: null，system_server 隨後 signal 11
 * 整輪重拉、開機動畫重播（diag 20261227-1657，#52 第三次重啟同形狀）。
 * 已刪的原廠檔 keep-hal 留名單也救不回，裝自家假 HAL：
 * 一顆加速度計（靜止、z=9.81），poll 阻塞回事件，不假裝有真硬體。
 * ro.hardware=retrobox 讓 libhardware 先命中 sensors.retrobox.so。
 *
 * ABI 照 Donut/Gingerbread 的 hardware/sensors.h：
 * sensor_t = name/vendor/version/handle/type/maxRange/resolution/
 * power/minDelay/reserved[8]；sensors_poll_device_t =
 * hw_device_t + activate/setDelay/poll。只用舊 bionic 有的符號
 * （malloc/free/nanosleep/clock_gettime），symbol gate 會擋新符號。
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;               /* HARDWARE_MODULE_TAG 'HWMT' */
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
    uint32_t tag;               /* HARDWARE_DEVICE_TAG 'HWDT' */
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
    int32_t minDelay;
    void *reserved[8];
} sensor_t;

typedef struct sensors_event_t {
    int32_t version;
    int32_t sensor;
    int32_t type;
    int32_t reserved0;
    int64_t timestamp;
    union {
        float v[3];
        struct { float x, y, z; };
    };
    int8_t status;
    uint8_t reserved1[3];
    uint32_t reserved2[4];
} sensors_event_t;

struct sensors_poll_device_t;
typedef struct sensors_poll_device_t {
    hw_device_t common;
    int (*activate)(struct sensors_poll_device_t *dev, int handle,
                    int enabled);
    int (*setDelay)(struct sensors_poll_device_t *dev, int handle,
                    int64_t ns);
    int (*poll)(struct sensors_poll_device_t *dev,
                sensors_event_t *data, int count);
} sensors_poll_device_t;

typedef struct sensors_module_t {
    hw_module_t common;
    int (*get_sensors_list)(struct sensors_module_t *module,
                            sensor_t const **list);
} sensors_module_t;

#define SENSOR_TYPE_ACCELEROMETER 1
#define ID_ACCELEROMETER 0

static const sensor_t rb_sensors[] = {
    {
        .name = "RetroBox Accelerometer",
        .vendor = "RetroBox",
        .version = 1,
        .handle = ID_ACCELEROMETER,
        .type = SENSOR_TYPE_ACCELEROMETER,
        .maxRange = 39.24f,     /* 4g */
        .resolution = 0.01f,
        .power = 0.5f,
        .minDelay = 10000,      /* 10ms */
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

typedef struct rb_sensors_device {
    sensors_poll_device_t dev;
    int enabled;
    int64_t delay_ns;
} rb_sensors_device;

static int rb_activate(sensors_poll_device_t *dev, int handle, int enabled)
{
    rb_sensors_device *d = (rb_sensors_device *)dev;
    if (handle != ID_ACCELEROMETER) return -22; /* -EINVAL */
    d->enabled = enabled;
    return 0;
}

static int rb_set_delay(sensors_poll_device_t *dev, int handle, int64_t ns)
{
    rb_sensors_device *d = (rb_sensors_device *)dev;
    if (handle != ID_ACCELEROMETER) return -22;
    if (ns < 10000000LL) ns = 10000000LL;
    d->delay_ns = ns;
    return 0;
}

static int rb_poll(sensors_poll_device_t *dev, sensors_event_t *data,
                   int count)
{
    rb_sensors_device *d = (rb_sensors_device *)dev;
    struct timespec ts;
    int64_t delay = d->delay_ns > 0 ? d->delay_ns : 200000000LL;

    if (count <= 0) return 0;
    /* 沒啟用時也要阻塞，不能回 0 讓 SensorService 空轉燒 CPU；
     * 啟用時照 delay 節奏回一筆靜止事件。 */
    ts.tv_sec = (time_t)(delay / 1000000000LL);
    ts.tv_nsec = (long)(delay % 1000000000LL);
    nanosleep(&ts, NULL);
    if (!d->enabled) return 0;

    memset(data, 0, sizeof(*data));
    data->version = (int32_t)sizeof(*data);
    data->sensor = ID_ACCELEROMETER;
    data->type = SENSOR_TYPE_ACCELEROMETER;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    data->timestamp = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    data->x = 0.0f;
    data->y = 0.0f;
    data->z = 9.81f;
    data->status = 3;           /* SENSOR_STATUS_ACCURACY_HIGH */
    return 1;
}

static int rb_close(hw_device_t *device)
{
    free(device);
    return 0;
}

static int rb_open(const hw_module_t *module, const char *id,
                   hw_device_t **device)
{
    rb_sensors_device *d;
    (void)id;
    d = calloc(1, sizeof(*d));
    if (!d) return -12;         /* -ENOMEM */
    d->dev.common.tag = 0x48574454;     /* 'HWDT' */
    d->dev.common.version = 0;
    d->dev.common.module = (hw_module_t *)module;
    d->dev.common.close = rb_close;
    d->dev.activate = rb_activate;
    d->dev.setDelay = rb_set_delay;
    d->dev.poll = rb_poll;
    d->delay_ns = 200000000LL;
    *device = &d->dev.common;
    return 0;
}

static hw_module_methods_t rb_methods = { .open = rb_open };

/* libhardware 用 dlsym("HMI") 找這個符號，id 必須是 "sensors" */
__attribute__((visibility("default"))) sensors_module_t HMI = {
    .common = {
        .tag = 0x48574d54,      /* 'HWMT' */
        .module_api_version = 0,
        .hal_api_version = 0,
        .id = "sensors",
        .name = "RetroBox Sensors",
        .author = "RetroBox",
        .methods = &rb_methods,
    },
    .get_sensors_list = rb_get_sensors_list,
};
