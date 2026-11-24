// Logging macros shared by the mod. Everything goes to logcat under the tag "zomg".
#pragma once
#include <android/log.h>

#ifndef ZOMG_TAG
#define ZOMG_TAG "zomg"
#endif

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, ZOMG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, ZOMG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, ZOMG_TAG, __VA_ARGS__)
