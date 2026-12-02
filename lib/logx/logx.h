#pragma once
#include <Arduino.h>

// 0: errors; 1: essential events and warnings; 2: diagnostics; 3: verbose.
#ifndef LOG_LEVEL
#define LOG_LEVEL 1
#endif

// 注意：宏不自动补换行——保留调用点自带的 \n，避免出现双空行。
#define LOGX_AT(lvl, fmt, ...) \
  do { if ((lvl) <= LOG_LEVEL) Serial.printf(fmt, ##__VA_ARGS__); } while (0)

#define LOGE(fmt, ...) LOGX_AT(0, "[E] " fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) LOGX_AT(1, "[W] " fmt, ##__VA_ARGS__)
#define LOGI(fmt, ...) LOGX_AT(1, "[I] " fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...) LOGX_AT(2, "[D] " fmt, ##__VA_ARGS__)
#define LOGV(fmt, ...) LOGX_AT(3, "[V] " fmt, ##__VA_ARGS__)
