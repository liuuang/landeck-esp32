#pragma once

// Public trust anchor and version floor for ordinary local builds.
// The release workflow supplies all three OTA values from its tag and configuration.
#define LANDECK_OFFICIAL_OTA_URL "https://github.com/liuuang/landeck-esp32/releases/latest/download"
#define LANDECK_LOCAL_OTA_BASELINE "1.0.1"
#define LANDECK_OFFICIAL_OTA_PUBLIC_KEY \
  "-----BEGIN PUBLIC KEY-----\n" \
  "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEyTtAbLfeE0m4qiejTgbBOhkdKp+j\n" \
  "baPQ+l1yjhPbd81Uxm0S+9YQTL286MPdecUPWrV/q6OhMBGA/Tzg8Zm72A==\n" \
  "-----END PUBLIC KEY-----\n"
