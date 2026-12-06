// ============================================================
// settings.cpp — 参数读写（Preferences / NVS）
// ============================================================
#include "settings.h"
#include "logx.h"
#include <Arduino.h>
#include <Preferences.h>
#include <cstring>

static const char* NVS_NS = "app";
static const char* NVS_KEY = "cfg";
static constexpr char kDisplayKey[] = "display";
static constexpr char kRoleKey[] = "role";
static constexpr char kCastRadioDelayKey[] = "castRadioDelay";
static constexpr uint8_t kDisplayVersion = 2;
static constexpr size_t kDisplayV1Size = 6;
static constexpr size_t kDisplayV2Size = 7;
static constexpr uint8_t kPeakEqTag[] = {0x96, 'L', 'D', 'P', 'E', 'Q', 1};
static constexpr size_t kPeakEqDataSize = 5;
static constexpr int kStoredPeakMinHz = 40;
static constexpr int kStoredPeakMaxHz = 16000;
static_assert(sizeof(kPeakEqTag) + kPeakEqDataSize <= sizeof(AppSettings::reservedLegacySource),
              "Peak EQ record must fit the existing settings layout");

#ifndef LANDECK_DEFAULT_ROLE
#define LANDECK_DEFAULT_ROLE 0
#endif
static_assert(LANDECK_DEFAULT_ROLE >= 0 && LANDECK_DEFAULT_ROLE <= 2, "Invalid default device role");
static constexpr DeviceRole kDefaultRole = static_cast<DeviceRole>(LANDECK_DEFAULT_ROLE);

static bool readPeakEq(const AppSettings& value, uint16_t& hz, uint16_t& q, int8_t& db) {
  if (std::memcmp(value.reservedLegacySource, kPeakEqTag, sizeof(kPeakEqTag)) != 0) return false;
  const uint8_t* data = value.reservedLegacySource + sizeof(kPeakEqTag);
  const uint16_t frequency = data[0] | uint16_t(data[1]) << 8;
  const uint16_t bandwidth = data[2] | uint16_t(data[3]) << 8;
  const int gain = data[4] + TuningLimits::EqMinDb;
  // A valid older record can be outside today's edit range. Keep its gain and Q.
  if (frequency < kStoredPeakMinHz || frequency > kStoredPeakMaxHz ||
      bandwidth < TuningLimits::PeakMinQ100 || bandwidth > TuningLimits::PeakMaxQ100 ||
      gain < TuningLimits::EqMinDb || gain > TuningLimits::EqMaxDb) return false;
  hz = constrain(frequency, TuningLimits::PeakMinHz, TuningLimits::PeakMaxHz);
  q = bandwidth;
  db = gain;
  return true;
}

static bool writeAppSettings(Preferences& p, const AppSettings& value, const TuningParameters& tuning) {
  // Commit all audio settings together while keeping the existing cfg size and version.
  AppSettings stored = value;
  std::memset(stored.reservedLegacySource, 0, sizeof(stored.reservedLegacySource));
  std::memcpy(stored.reservedLegacySource, kPeakEqTag, sizeof(kPeakEqTag));
  uint8_t* data = stored.reservedLegacySource + sizeof(kPeakEqTag);
  data[0] = static_cast<uint8_t>(tuning.peakHz);
  data[1] = static_cast<uint8_t>(tuning.peakHz >> 8);
  data[2] = static_cast<uint8_t>(tuning.peakQ100);
  data[3] = static_cast<uint8_t>(tuning.peakQ100 >> 8);
  data[4] = static_cast<uint8_t>(tuning.peakDb - TuningLimits::EqMinDb);
  return p.putBytes(NVS_KEY, &stored, sizeof(stored)) == sizeof(stored);
}

bool Settings::load() {
  Preferences p;
  if (!p.begin(NVS_NS, true)) return false;
  size_t n = p.getBytesLength(NVS_KEY);
  bool ok = false;
  if (n == sizeof(AppSettings)) {
    size_t got = p.getBytes(NVS_KEY, &m_s, sizeof(m_s));
    ok = (got == sizeof(m_s)) && (m_s.version == SETTINGS_VERSION);
  }
  if (!ok || !readPeakEq(m_s, peakHz, peakQ100, peakDb)) {
    const TuningParameters defaults;
    peakHz = constrain(p.getUShort("eqHz", defaults.peakHz), TuningLimits::PeakMinHz, TuningLimits::PeakMaxHz);
    peakQ100 = constrain(p.getUShort("eqQ", defaults.peakQ100), TuningLimits::PeakMinQ100, TuningLimits::PeakMaxQ100);
    peakDb = constrain(p.getChar("eqDb", defaults.peakDb), TuningLimits::EqMinDb, TuningLimits::EqMaxDb);
  }
  if (ok) std::memset(m_s.reservedLegacySource, 0, sizeof(m_s.reservedLegacySource));
  const uint8_t storedRole = p.getUChar(kRoleKey, static_cast<uint8_t>(kDefaultRole));
  if (storedRole <= static_cast<uint8_t>(DeviceRole::Slave)) m_role = static_cast<DeviceRole>(storedRole);
  const uint16_t storedDelay = p.getUShort(kCastRadioDelayKey, CastRadioDelayDefaultSeconds);
  if (storedDelay <= CastRadioDelayMaxSeconds) m_castRadioDelaySeconds = storedDelay;
  // v1 沿用原有屏保时间，语言采用默认值。
  uint8_t display[kDisplayV2Size];
  const size_t displaySize = p.isKey(kDisplayKey) ? p.getBytesLength(kDisplayKey) : 0;
  const bool displayV2 = displaySize == sizeof(display);
  if ((displaySize == kDisplayV1Size || displayV2) &&
      p.getBytes(kDisplayKey, display, displaySize) == displaySize &&
      display[0] == (displayV2 ? kDisplayVersion : 1) && display[1] <= 1) {
    DisplaySettings value;
    value.enabled = display[1] != 0;
    value.animationSeconds = display[2] | (uint16_t(display[3]) << 8);
    value.blankSeconds = display[4] | (uint16_t(display[5]) << 8);
    if (displayV2) value.language = static_cast<DisplayLanguage>(display[6]);
    if (validDisplay(value)) m_display = value;
  }
  p.end();
  return ok;
}

bool Settings::save() {
  if (!validBufferWatermarks(m_s.targetMs, m_s.startMs)) return false;
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  m_s.version = SETTINGS_VERSION;
  const bool saved = writeAppSettings(p, m_s, tuning());
  if (saved) {
    // Older firmware reads these keys instead of the record stored in cfg.
    if (p.getUShort("eqHz", 0) != peakHz) p.putUShort("eqHz", peakHz);
    if (p.getUShort("eqQ", 0) != peakQ100) p.putUShort("eqQ", peakQ100);
    if (p.getChar("eqDb", INT8_MIN) != peakDb) p.putChar("eqDb", peakDb);
  }
  p.end();
  if (!saved) return false;
  LOGD("[设置] 已保存到 NVS（saved）: name=%s vol=%u%% target=%ums start=%ums eq=%d/%ddB gain=%ddB limit=%u%%\n",
       m_s.deviceName, m_s.volumePct, m_s.targetMs, m_s.startMs,
       m_s.bassDb, m_s.trebleDb, m_s.gainCeilDb, m_s.limitThPct);
  return true;
}

TuningParameters Settings::tuning() const {
  TuningParameters value;
  value.bassDb = m_s.bassDb;
  value.trebleDb = m_s.trebleDb;
  value.peakHz = peakHz;
  value.peakDb = peakDb;
  value.peakQ100 = peakQ100;
  value.gainCeilDb = m_s.gainCeilDb;
  value.limitThPct = m_s.limitThPct;
  return value;
}

void Settings::setTuning(const TuningParameters& value) {
  m_s.bassDb = value.bassDb;
  m_s.trebleDb = value.trebleDb;
  peakHz = value.peakHz;
  peakDb = value.peakDb;
  peakQ100 = value.peakQ100;
  m_s.gainCeilDb = value.gainCeilDb;
  m_s.limitThPct = value.limitThPct;
}

bool Settings::saveAudio(uint8_t volume, const TuningParameters& value, uint16_t targetMs, uint16_t startMs) {
  const AppSettings previous = m_s;
  const TuningParameters previousTuning = tuning();
  m_s.volumePct = volume;
  m_s.targetMs = targetMs;
  m_s.startMs = startMs;
  setTuning(value);
  if (save()) return true;
  m_s = previous;
  setTuning(previousTuning);
  return false;
}

bool Settings::begin() {
  m_role = kDefaultRole;
  m_castRadioDelaySeconds = CastRadioDelayDefaultSeconds;
  bool loaded = load();
  m_firstBoot = !loaded;
  if (!loaded) {
    LOGD("[SET] Loaded defaults\n");
    m_s = AppSettings();
  }
  // 夹一下非法值（手工改 NVS 或旧版本迁移都可能越界）
  if (m_s.volumePct > 100) m_s.volumePct = 100;
  if (m_s.targetMs < 200)  m_s.targetMs = 200;
  if (m_s.targetMs > 8000) m_s.targetMs = 8000;
  if (m_s.startMs  < 100)  m_s.startMs  = 100;
  if (m_s.startMs  > 2000) m_s.startMs  = 2000;
  if (!validBufferWatermarks(m_s.targetMs, m_s.startMs)) {
    m_s.targetMs = m_s.startMs + MinBufferHeadroomMs;
  }
  if (m_s.bassDb   < -12) m_s.bassDb = -12;
  if (m_s.bassDb   > 12)  m_s.bassDb = 12;
  if (m_s.trebleDb < -12) m_s.trebleDb = -12;
  if (m_s.trebleDb > 12)  m_s.trebleDb = 12;
  if (m_s.gainCeilDb < -12) m_s.gainCeilDb = -12;
  if (m_s.gainCeilDb > 0)   m_s.gainCeilDb = 0;
  if (m_s.limitThPct < 50) m_s.limitThPct = 50;
  if (m_s.limitThPct > 95) m_s.limitThPct = 95;

  // API token 为空就生成一个（8 位十六进制，够局域网用）
  if (!m_s.apiToken[0]) {
    snprintf(m_s.apiToken, sizeof(m_s.apiToken), "%08lx",
             (unsigned long)esp_random());
    LOGD("[SET] API token generated\n");
  }
  return loaded || save();
}

bool Settings::saveRole(DeviceRole role) {
  const uint8_t value = static_cast<uint8_t>(role);
  if (value > static_cast<uint8_t>(DeviceRole::Slave)) return false;
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  const bool ok = p.putUChar(kRoleKey, value) == sizeof(value);
  p.end();
  if (ok) m_role = role;
  return ok;
}

bool Settings::saveCastRadioDelaySeconds(uint16_t seconds) {
  if (seconds > CastRadioDelayMaxSeconds) return false;
  if (seconds == m_castRadioDelaySeconds) return true;
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  const bool ok = p.putUShort(kCastRadioDelayKey, seconds) == sizeof(seconds);
  p.end();
  if (ok) m_castRadioDelaySeconds = seconds;
  return ok;
}

bool Settings::saveDeviceName(const char* name) {
  if (!name || !*name) return false;
  const size_t length = std::strlen(name);
  if (length >= sizeof(m_s.deviceName)) return false;

  AppSettings next = m_s;
  next.version = SETTINGS_VERSION;
  std::memset(next.deviceName, 0, sizeof(next.deviceName));
  std::memcpy(next.deviceName, name, length);
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  const bool ok = writeAppSettings(p, next, tuning());
  p.end();
  if (ok) m_s = next;
  return ok;
}

bool Settings::validDisplay(const DisplaySettings& value) {
  return (value.language == DisplayLanguage::English || value.language == DisplayLanguage::Chinese) &&
         value.blankSeconds >= 15 && value.blankSeconds <= 3600 &&
         (value.animationSeconds == 0 ||
          (value.animationSeconds >= 5 && value.animationSeconds < value.blankSeconds));
}

bool Settings::saveDisplay(const DisplaySettings& value) {
  if (!validDisplay(value)) return false;
  const uint8_t display[kDisplayV2Size] = {
    kDisplayVersion, uint8_t(value.enabled),
    uint8_t(value.animationSeconds), uint8_t(value.animationSeconds >> 8),
    uint8_t(value.blankSeconds), uint8_t(value.blankSeconds >> 8),
    uint8_t(value.language)
  };
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  const bool ok = p.putBytes(kDisplayKey, display, sizeof(display)) == sizeof(display);
  p.end();
  if (ok) m_display = value;
  return ok;
}

bool Settings::factoryReset() {
  Preferences p;
  if (!p.begin(NVS_NS, false)) return false;
  bool ok = p.clear();
  p.end();
  m_s = AppSettings();
  m_display = DisplaySettings();
  m_role = kDefaultRole;
  if (ok) m_castRadioDelaySeconds = CastRadioDelayDefaultSeconds;
  peakHz = 1000; peakQ100 = 100; peakDb = 0;
  LOGW("[设置] 已恢复出厂参数（factory reset）\n");
  return ok;
}
