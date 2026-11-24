#include "log.h"

#include <sys/system_properties.h>

#include <cstring>

namespace zomg {

namespace {

char level_char(int prio) {
  switch (prio) {
    case ANDROID_LOG_VERBOSE: return 'V';
    case ANDROID_LOG_DEBUG: return 'D';
    case ANDROID_LOG_INFO: return 'I';
    case ANDROID_LOG_WARN: return 'W';
    case ANDROID_LOG_ERROR: return 'E';
    default: return '?';
  }
}

// Returns 0 for an unrecognised value.
int parse_level(const char *s) {
  if (s[0] == '\0' || s[1] != '\0') return 0;
  switch (s[0]) {
    case 'v': case 'V': return ANDROID_LOG_VERBOSE;
    case 'd': case 'D': return ANDROID_LOG_DEBUG;
    case 'i': case 'I': return ANDROID_LOG_INFO;
    case 'w': case 'W': return ANDROID_LOG_WARN;
    case 'e': case 'E': return ANDROID_LOG_ERROR;
    default: return 0;
  }
}

}  // namespace

LogConfig log_init() {
  char level_prop[PROP_VALUE_MAX] = "";
  char shdebug_prop[PROP_VALUE_MAX] = "";
  // A missing or unreadable property yields an empty string (len 0): defaults apply.
  __system_property_get("debug.zomg.loglevel", level_prop);
  __system_property_get("debug.zomg.shdebug", shdebug_prop);

  int level = ANDROID_LOG_INFO;
  if (level_prop[0] != '\0') {
    int parsed = parse_level(level_prop);
    if (parsed != 0) {
      level = parsed;
    } else {
      __android_log_print(ANDROID_LOG_WARN, ZOMG_TAG, "log: unknown debug.zomg.loglevel='%s', using I", level_prop);
    }
  }
  g_log_level.store(level, std::memory_order_relaxed);

  LogConfig cfg;
  cfg.shadowhook_debug = std::strcmp(shdebug_prop, "1") == 0;

  // Unconditional: this line documents the effective configuration whatever the level is.
  __android_log_print(ANDROID_LOG_INFO, ZOMG_TAG,
                      "log: level=%c floor=%c shadowhook_debug=%d (props: loglevel='%s', shdebug='%s')",
                      level_char(level), level_char(ZOMG_LOG_MIN_LEVEL), cfg.shadowhook_debug ? 1 : 0, level_prop,
                      shdebug_prop);
  return cfg;
}

}  // namespace zomg
