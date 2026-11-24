// Logging macros shared by the mod. Everything goes to logcat under the tag "zomg".
//
// Levels: LOGV < LOGD < LOGI < LOGW < LOGE (numeric values match android_LogPriority).
//  - Compile-time floor: -DZOMG_LOG_MIN_LEVEL=<2..6> (CMake cache var ZOMG_LOG_MIN_LEVEL=V|D|I|W|E,
//    default D). Calls below the floor compile out; their arguments are never evaluated.
//  - Runtime level: default I. zomg::log_init() (called once from the libzomg constructor) reads
//    the system property debug.zomg.loglevel (v|d|i|w|e). A disabled call costs one relaxed load
//    and a compare, and does not call __android_log_print.
#pragma once
#include <android/log.h>

#include <atomic>

#ifndef ZOMG_TAG
#define ZOMG_TAG "zomg"
#endif

#ifndef ZOMG_LOG_MIN_LEVEL
#define ZOMG_LOG_MIN_LEVEL ANDROID_LOG_DEBUG
#endif

namespace zomg {

inline std::atomic<int> g_log_level{ANDROID_LOG_INFO};

inline bool log_enabled(int prio) { return prio >= g_log_level.load(std::memory_order_relaxed); }

struct LogConfig {
  bool shadowhook_debug = false;  // debug.zomg.shdebug == "1"
};

// Reads the debug.zomg.* properties once, sets the runtime level and logs one INFO line.
// Never fails: unreadable or unknown values fall back to the defaults.
LogConfig log_init();

}  // namespace zomg

#define ZOMG_LOG(prio, ...)                                                      \
  do {                                                                           \
    if constexpr ((prio) >= ZOMG_LOG_MIN_LEVEL) {                                \
      if (::zomg::log_enabled(prio)) __android_log_print((prio), ZOMG_TAG, __VA_ARGS__); \
    }                                                                            \
  } while (0)

#define LOGV(...) ZOMG_LOG(ANDROID_LOG_VERBOSE, __VA_ARGS__)
#define LOGD(...) ZOMG_LOG(ANDROID_LOG_DEBUG, __VA_ARGS__)
#define LOGI(...) ZOMG_LOG(ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGW(...) ZOMG_LOG(ANDROID_LOG_WARN, __VA_ARGS__)
#define LOGE(...) ZOMG_LOG(ANDROID_LOG_ERROR, __VA_ARGS__)
