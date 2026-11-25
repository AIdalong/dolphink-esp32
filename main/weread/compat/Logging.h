#pragma once

// CrossMux Logging.h shim, mapped onto ESP_LOG.
// Origin becomes a tag suffix so serial traces read like `wr:WR`, `wr:JPG`, ...

#include <esp_log.h>

// 0 = errors only, 1 = info, 2 = debug. Matches CrossMux semantics.
#ifndef WEREAD_COMPAT_LOG_LEVEL
#define WEREAD_COMPAT_LOG_LEVEL 2
#endif

#if WEREAD_COMPAT_LOG_LEVEL >= 0
#define LOG_ERR(origin, fmt, ...) ESP_LOGE("wr:" origin, fmt, ##__VA_ARGS__)
#else
#define LOG_ERR(origin, fmt, ...) \
  do {                            \
  } while (0)
#endif

#if WEREAD_COMPAT_LOG_LEVEL >= 1
#define LOG_INF(origin, fmt, ...) ESP_LOGI("wr:" origin, fmt, ##__VA_ARGS__)
#else
#define LOG_INF(origin, fmt, ...) \
  do {                            \
  } while (0)
#endif

#if WEREAD_COMPAT_LOG_LEVEL >= 2
#define LOG_DBG(origin, fmt, ...) ESP_LOGD("wr:" origin, fmt, ##__VA_ARGS__)
#else
#define LOG_DBG(origin, fmt, ...) \
  do {                            \
  } while (0)
#endif
