// ============================================================
// settings.h — 设备参数（NVS 持久化，网页可改）
//
// 设计原则（借鉴小电拼"软件定义硬件"）：能用参数调的都不写死在代码里。
// 结构体整块存 NVS，带版本号，以后加字段只改结构和版本即可迁移。
//
// 谁在读：
//   · Player      → 缓冲（targetMs/startMs）、调音（bass/treble/gainCeil/limit）
//   · ControlPanel→ 网页读写、DLNA 设备名、MCP API 开关与 token
// ============================================================
#pragma once
#include <cmath>
#include <stdint.h>
#include "tuning.h"

#define SETTINGS_VERSION 1

struct AppSettings {
  uint16_t version = SETTINGS_VERSION;
  // ---- 基本 ----
  char     deviceName[40] = "LanDeck";                 // 网页和 DLNA 显示名
  uint8_t  reservedLegacySource[200] = {};              // 兼容已有 NVS 记录的字节布局
  uint8_t  volumePct      = DefaultVolumePct;          // 0..100
  // ---- 缓冲（跟手 vs 抗卡）----
  uint16_t targetMs       = PlaybackBuffer::DefaultTargetMs;  // 稳态水位
  uint16_t startMs        = PlaybackBuffer::DefaultStartMs;   // 首声门槛
  // ---- 调音 ----
  int8_t   bassDb         = 0;                         // 低音架 -12..+12 dB（120Hz）
  int8_t   trebleDb       = 0;                         // 高音架 -12..+12 dB（5kHz）
  int8_t   gainCeilDb     = -6;                        // 满音量数字增益上限（-12..0）
  uint8_t  limitThPct     = 70;                        // 软限幅门限（50..95 %FS）
  // ---- MCP / 外部 API ----
  uint8_t  apiEnabled     = 1;                         // 1=允许局域网 /api/* 调用
  char     apiToken[24]   = "";                        // 空 = 每次启动随机生成（见 Settings::begin）
};

enum class DisplayLanguage : uint8_t { English = 0, Chinese = 1 };
enum class DeviceRole : uint8_t { Single = 0, Host = 1, Slave = 2 };

struct DisplaySettings {
  bool enabled = true;
  uint16_t animationSeconds = 30;  // 0 关闭动画
  uint16_t blankSeconds = 120;
  DisplayLanguage language = DisplayLanguage::Chinese;
};

class Settings {
public:
  // 读 NVS；没有则写入默认值并返回 true。token 为空时随机生成一个。
  bool begin();
  const AppSettings& get() const { return m_s; }
  // 整块写回 NVS（先改 get() 的副本再 save 更安全，见 web 处理）
  AppSettings& mutableGet() { return m_s; }
  bool save();
  TuningParameters tuning() const;
  static constexpr bool validBufferWatermarks(uint16_t targetMs, uint16_t startMs) {
    return targetMs >= static_cast<uint32_t>(startMs) + MinBufferHeadroomMs;
  }
  bool saveAudio(uint8_t volume, const TuningParameters& tuning, uint16_t targetMs, uint16_t startMs);
  bool saveDeviceName(const char* name);
  DeviceRole role() const { return m_role; }
  bool saveRole(DeviceRole role);
  static constexpr uint16_t CastRadioDelayDefaultSeconds = 10;
  static constexpr uint16_t CastRadioDelayMaxSeconds = 300;
  uint16_t castRadioDelaySeconds() const { return m_castRadioDelaySeconds; }
  bool saveCastRadioDelaySeconds(uint16_t seconds);
  const DisplaySettings& display() const { return m_display; }
  static bool validDisplay(const DisplaySettings& value);
  bool saveDisplay(const DisplaySettings& value);
  // 中频参数单独保存在内存，落盘时随 cfg 同步保存，兼容旧 NVS 键。
  uint16_t peakHz = 1000, peakQ100 = 100;
  int8_t peakDb = 0;
  // 清掉本设备所有参数（含 WiFi 凭据由 WifiMgr 自己负责，这里不管）
  bool factoryReset();

  // 便于网页显示的几个派生值
  int32_t gainCeilQ16() const { return (int32_t)(65536.0 * std::pow(10.0, m_s.gainCeilDb / 20.0)); }
  int32_t limitThAbs()  const { return (int32_t)(32767.0 * m_s.limitThPct / 100.0); }

  // 本次启动使用默认参数时返回 true。
  bool wasFirstBoot() const { return m_firstBoot; }

private:
  static constexpr uint16_t MinBufferHeadroomMs = 100;
  AppSettings m_s;
  DisplaySettings m_display;
  DeviceRole m_role = DeviceRole::Single;
  uint16_t m_castRadioDelaySeconds = CastRadioDelayDefaultSeconds;
  bool m_firstBoot = false;
  bool load();
  void setTuning(const TuningParameters& tuning);
};
