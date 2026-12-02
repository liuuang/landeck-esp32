// ============================================================
// player.h — 单机播放引擎（解码泵 + PSRAM 抖动缓冲 + I2S 出声泵）
//
// 目的：把"能出声"这套东西封装成库，应用层（src/mono.cpp）只剩组装与业务。
// 以前这些逻辑全堆在 mono.cpp 里（420 行），改一个缓冲参数要翻半天，也没法复用。
//
// 数据流（两条任务，双核分工）：
//   core0 解码泵 prio3 : SourceURL::loop() → 解码库钩子 onPCM() → PSRAM 环形缓冲
//   core1 出声泵 prio5 : 环形缓冲 → 音量/软限幅 → I2S(PCM5102)
//   控制面/Web    core1 : loopTask（不抢出声，出声任务优先级更高）
//
// 关键行为（都是踩过的坑，写在库里面，应用层不用再管）：
//   · 背压：缓冲到目标水位最多等 300ms，换歌或停止可立即放弃旧块
//   · 暂停：冻结消费、输出静音，缓冲原位保留 → 恢复无缝
//   · 播完：解码 EOF 后等缓冲放完（<46ms）才置"曲目结束"事件，交给应用发 STOPPED
//   · Seek/换歌/停止：按会话代次清缓冲 + 增益归零淡入
//   · 采样率切换：先清缓冲再改 I2S 时钟，避免旧速率残帧
//   · 电平：满音量数字增益上限（默认 -6dB）+ 软限幅，防止灌爆音箱 AUX
//   · 进度：每块把"已出声帧数"和"未出声积压"回写给 Source → DLNA 进度与声音同步
//
// 用法（见 src/mono.cpp）：
//   Player pl;  Player::Config cfg;  cfg.mck = 47;
//   pl.begin(cfg, src);              // 建缓冲 + 装 I2S + 起两条任务
//   void loop() { if (pl.takeTrackEnded()) ctrl.onTrackEnded(); }
// ============================================================
#pragma once
#include <Arduino.h>
#include <atomic>
#include <driver/i2s.h>
#include "source_url.h"   // 本引擎专用于 ESP32-audioI2S 音源（依赖其 onPCM/音量接口）
#include "i2s_dac.h"
#include "pcmbuf.h"
#include "tuning.h"

class Player {
public:
  struct Config {
    // ---- 引脚（S3 → PCM5102；MCLK 必须接）----
    int bck = 21, ws = 19, data = 20, mck = 47;
    i2s_port_t i2sPort = I2S_NUM_1;   // NUM_0 留给解码库占位 I2S
    // ---- 缓冲 ----
    uint32_t ringBytes   = 1u * 1024 * 1024; // PCM 缓冲：容纳最高 4s 自适应水位（48k 立体声）
    uint32_t inputPsram  = 5u * 1024 * 1024; // 压缩数据更省空间，优先用于抗网络抖动
    uint32_t targetMs    = PlaybackBuffer::DefaultTargetMs;  // 稳态水位
    uint32_t startMs     = PlaybackBuffer::DefaultStartMs;   // 起播门槛
    uint32_t blockFrames = 512;              // 每次推送/消费的帧数（≈11.6ms）
    // ---- 电平 ----
    int gainCeilQ16 = 32768;   // 满音量数字增益上限：32768=0.5=-6dB（防过载）
    int limitTh     = 22937;   // 软限幅门限：0.70×32768 ≈ -3dBFS
    // ---- 任务 ----
    int decodeCore = 0, outCore = 1;
    int decodePrio = 3, outPrio = 5;
    uint32_t decodeStack = 10240, outStack = 4096;
  };

  struct Stats {
    uint32_t ringBytes;    // 当前缓冲水位（字节）
    uint32_t ringMs;       // 同上，折算毫秒
    uint32_t sampleRate;
    uint32_t targetMs;
    uint32_t dspMaxUs;
    uint32_t outputGapMaxUs;
    uint32_t pendingBytes; // 部分写入后仍需送给 I2S 的 PCM
    int      volume;       // 0..100（百分比，与 DLNA/网页显示一致）
    bool     playing;      // 出声泵是否在放
    uint32_t under;        // 累计欠载补零次数
    uint32_t rebufferCount;
    uint32_t shortWrites;  // PCM 写入少于请求的次数，含零字节写入
    uint32_t zeroWrites;
    uint32_t drop;         // 累计丢弃帧数
    uint32_t backpressure; // 累计背压等待次数
    uint32_t fillBlocks;   // 累计解码推入块数
    uint32_t limitBlocks;  // 累计软限幅介入块数（>0 表示信号过载）
  };

  // 建缓冲、装 I2S、起"解码泵 + 出声泵"两条任务。返回 false 表示硬件初始化失败。
  bool begin(const Config& cfg, SourceURL* src);

  // 应用主循环里调一次：目前只做统计打印（LOGD），保留给后续事件扩展。
  void loop();

  // 曲目"真正放完"事件（缓冲已放完）。取一次清一次——应用据此发 DLNA STOPPED。
  // ⚠️ 必须由主循环（loopTask）调用后的处理函数执行，不要在出声任务里做网络操作。
  bool takeTrackEnded();

  // 状态与诊断（网页/日志/串口命令都能直接用）
  Stats stats() const;
  bool isReady() const { return m_ready; }
  bool isPlaying() const { return m_playing.load(); }
  uint32_t sampleRate() const { return m_sr.load(); }

  // 出声任务在下一块应用完整的调音参数。
  void setTuning(const TuningParameters& parameters);

  // ---- 音量（P3：唯一入口是 ControlPanel::setVolumePct，出声泵不再读库的 0..21）----
  // 0..100 直接给百分比，避免 v*21/100 压成 22 档、1-4% 全变静音；出声泵里再按
  // 平方曲线换成增益（听感更接近线性）。
  void setVolumePct(int pct) { m_volPct = (pct < 0) ? 0 : (pct > 100 ? 100 : pct); }
  void setMute(bool m)       { m_mute = m; }
  int  volumePct() const     { return m_volPct; }
  bool mute() const          { return m_mute; }

  // 解码库钩子转发：实现 audio_process_extern() 的固件里调这个（见 src/mono.cpp）
  void onExternalPCM(int16_t* buff, uint16_t frames, bool* continueI2S);

private:
  // 二阶滤波器（transposed direct form II），每声道一套状态
  struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {0, 0}, z2[2] = {0, 0};
    bool  active = false;
    inline float process(float x, int ch) {
      float y = b0 * x + z1[ch];
      z1[ch] = b1 * x - a1 * y + z2[ch];
      z2[ch] = b2 * x - a2 * y;
      return y;
    }
    void reset() { z1[0] = z1[1] = z2[0] = z2[1] = 0; }
  };
  Biquad m_eqLow, m_eqHigh, m_eqPeak;
  struct DspTuning {
    TuningParameters parameters;
    int32_t gainCeilQ16 = 32768;
    int32_t limitTh = 22937;
  };
  portMUX_TYPE m_tuneMux = portMUX_INITIALIZER_UNLOCKED;
  DspTuning m_tuning;
  std::atomic<uint32_t> m_targetMs{PlaybackBuffer::DefaultTargetMs};
  uint32_t m_stableSince = 0, m_lastUnderMs = 0;
  float m_limiterGain = 1.0f;
  std::atomic<uint32_t> m_dspMaxUs{0}, m_outputGapMaxUs{0};
  std::atomic<int> m_volPct{DefaultVolumePct};   // 音量百分比 0..100
  std::atomic<bool> m_mute{false};       // 静音通过渐变将增益降到零
  void updateEq(const TuningParameters& tuning, const TuningParameters& previous,
                float sampleRate, bool rateChanged);

private:
  Config     m_cfg;
  SourceURL* m_src = NULL;
  PCMBuf     m_ring;
  I2SDAC     m_dac;
  bool       m_ready = false;

  std::atomic<uint32_t> m_sr{44100};
  std::atomic<uint32_t> m_ringGeneration{0};
  std::atomic<uint32_t> m_trackEnded{0};
  mutable portMUX_TYPE m_ringMux = portMUX_INITIALIZER_UNLOCKED;
  uint32_t m_pendingRate = 0, m_rateGeneration = 0; // protected by m_ringMux
  std::atomic<uint32_t> m_under{0}, m_drop{0}, m_bp{0}, m_fill{0}, m_limit{0};
  std::atomic<uint32_t> m_pendingBytes{0}, m_rebufferCount{0}, m_shortWrites{0}, m_zeroWrites{0};

  // 出声泵本地状态（只有消费任务用）
  int32_t  m_gain = 0;      // Q16 当前增益
  std::atomic<bool> m_playing{false};
  uint32_t m_starve = 0;
  uint32_t m_statMs = 0, m_s0 = 0, m_d0 = 0, m_b0 = 0, m_f0 = 0, m_l0 = 0;

  void decodeTaskFn();      // core0
  void outTaskFn();         // core1
  uint32_t bufferedBytes() const;
  void flushRing(uint32_t generation, const char* why);
  static void decodeTrampoline(void* arg);
  static void outTrampoline(void* arg);
};
