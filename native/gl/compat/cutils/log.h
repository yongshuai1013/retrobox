// RetroBox：直接用 liblog 的 __android_log_print（2.3 與 4.x 都有）。
#pragma once
#include <android/log.h>
#include <assert.h>

#ifndef LOG_TAG
#define LOG_TAG "rbgl"
#endif
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define ALOGV(...) ((void)0)
#define ALOG_ASSERT(cond, ...) assert(cond)
